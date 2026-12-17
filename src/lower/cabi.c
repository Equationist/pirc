/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "lower/lower.h"
#include "target/abi.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    bool           has_retbuf;
    PirType        retbuf_agg_ty;
    PirAbiArgInfo  ret_info;
    PirAbiArgInfo *param_infos;
    uint32_t       orig_param_count;
    PirAbiRegState end_reg_state;
    bool           needs_rewrite;
} CabiPlan;

static bool build_plan(const PirModule *mod, const PirTargetSpec *target,
                       PirCallingConv cc, const PirParamDecl *params,
                       uint32_t param_count, PirType ret_type, uint32_t ret_count,
                       bool is_variadic, PirCabiRetKind cabi_ret_kind,
                       PirDiag *diag, uint32_t line, CabiPlan *plan) {
    memset(plan, 0, sizeof(*plan));
    plan->orig_param_count = param_count;
    if (cc != PIR_CC_C) return true;

    /* Idempotency for LIR re-ingestion (--emit-lir): skip functions/signatures that already
     * carry lowered C ABI metadata or multi-value returns so ABI attributes are preserved. */
    if (cabi_ret_kind != PIR_CABI_RET_NONE || ret_count >= 2u) return true;
    for (uint32_t i = 0u; i < param_count; ++i) {
        if (params[i].abi_byval_size > 0u || params[i].abi_byval_align != 0u ||
            params[i].abi_stack_align != 0u || params[i].abi_force_stack ||
            params[i].abi_group_words != 0u) {
            return true;
        }
    }

    PirAbiRegState st = { 0u, 0u, 0u, is_variadic, false };
    uint32_t start_p = 0u;

    if (param_count > 0u && params[0].abi_kind == PIR_PARAM_RETBUF) {
        plan->has_retbuf    = true;
        plan->retbuf_agg_ty = params[0].abi_type;
        plan->needs_rewrite = true;
        if (is_variadic && (target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_THUMB1 ||
                            target->arch == PIR_ARCH_ARM32)) {
            /* AAPCS32 §6.5: variadic functions always use the Base Standard (never VFP HFA return). */
            PirTypeLayout rly = pir_type_layout(mod, target, params[0].abi_type);
            memset(&plan->ret_info, 0, sizeof(plan->ret_info));
            if (rly.size == 0u || pir_abi_is_pad_only_agg(mod, params[0].abi_type)) {
                plan->ret_info.kind      = PIR_ABI_DIRECT;
                plan->ret_info.reg_count = 0u;
            } else if (!pir_abi_is_forced_memory(mod, params[0].abi_type) && rly.size <= 4u) {
                plan->ret_info.kind      = PIR_ABI_DIRECT;
                plan->ret_info.reg_count = 1u;
                plan->ret_info.gp_used   = 1u;
                plan->ret_info.regs[0]   = pir_type_scalar(PIR_SCALAR_I32);
            } else {
                plan->ret_info.kind    = PIR_ABI_INDIRECT;
                plan->ret_info.gp_used = 1u;
            }
        } else if (!pir_abi_classify_retbuf(mod, target, params[0].abi_type, &plan->ret_info)) {
            pir_diag_error(diag, line, 0u, "unsupported C ABI target for retbuf");
            return false;
        }
        if (plan->ret_info.kind == PIR_ABI_INDIRECT) {
            st.gp_used += plan->ret_info.gp_used;
        }
        start_p = 1u;
    } else if (pir_abi_ret_uses_hidden_sret(target, ret_type)) {
        st.gp_used += 1u;
    }

    if (param_count > 0u) {
        plan->param_infos = (PirAbiArgInfo *)calloc(param_count, sizeof(PirAbiArgInfo));
        if (!plan->param_infos) abort();
    }
    for (uint32_t i = start_p; i < param_count; ++i) {
        if (!pir_abi_classify_param(mod, target, &params[i], &st, &plan->param_infos[i])) {
            pir_diag_error(diag, line, 0u, "unsupported C ABI target for parameter %u", i);
            return false;
        }
        if (params[i].abi_kind != PIR_PARAM_NORMAL ||
            plan->param_infos[i].kind == PIR_ABI_INDIRECT ||
            plan->param_infos[i].pad_gp_before > 0u ||
            plan->param_infos[i].pad_fp_before > 0u ||
            plan->param_infos[i].stack_align > 0u ||
            plan->param_infos[i].force_stack) {
            plan->needs_rewrite = true;
        }
    }
    plan->end_reg_state = st;
    return true;
}

static PirOperand clear_call_meta(PirOperand op) {
    pir_op_strip_call_meta(&op);
    return op;
}

static uint32_t clamp_field_align(uint32_t base_al, uint64_t off, uint32_t want_al) {
    uint32_t al = want_al > 0u ? want_al : 1u;
    if (base_al > 0u && base_al < al) al = base_al;
    while (al > 1u && (off % al) != 0u) {
        al >>= 1u;
    }
    return al;
}

static uint64_t abi_reg_offset(const PirModule *mod, const PirTargetSpec *target,
                               const PirAbiArgInfo *info, uint32_t k) {
    if (info->has_reg_offsets) {
        return info->reg_offsets[k];
    }
    uint64_t off = 0u;
    for (uint32_t i = 0u; i < k; ++i) {
        off += pir_type_layout(mod, target, info->regs[i]).size;
    }
    return off;
}

static uint32_t reg_bundle_info(const PirModule *mod, const PirTargetSpec *target,
                                const PirAbiArgInfo *info, uint64_t *out_total, uint32_t *out_max_al) {
    uint64_t tot = 0u;
    uint32_t mal = 1u;
    for (uint32_t k = 0u; k < info->reg_count; ++k) {
        PirTypeLayout rl = pir_type_layout(mod, target, info->regs[k]);
        uint64_t end = abi_reg_offset(mod, target, info, k) + rl.size;
        if (end > tot) tot = end;
        if (rl.align > mal) mal = rl.align;
    }
    *out_total  = tot;
    *out_max_al = mal;
    return info->reg_count;
}

typedef PIR_VEC(PirOperand) PirOperandVec;

typedef struct {
    uint64_t off;
    uint64_t size;
    uint32_t idx;
} CabiLayoutSpan;

static int cmp_cabi_layout_span(const void *a, const void *b) {
    const CabiLayoutSpan *sa = (const CabiLayoutSpan *)a;
    const CabiLayoutSpan *sb = (const CabiLayoutSpan *)b;
    if (sa->off != sb->off) return (sa->off < sb->off) ? -1 : 1;
    if (sa->size != sb->size) return (sa->size < sb->size) ? -1 : 1;
    return (sa->idx < sb->idx) ? -1 : (sa->idx > sb->idx) ? 1 : 0;
}

static CabiLayoutSpan *cabi_sort_layout_spans(const PirModule *mod, const PirTargetSpec *target,
                                              const PirAggDef *agg, CabiLayoutSpan *stack_buf,
                                              uint32_t stack_cap) {
    uint32_t n = agg->field_count;
    CabiLayoutSpan *spans = (n <= stack_cap) ? stack_buf
                                             : (CabiLayoutSpan *)malloc((size_t)n * sizeof(CabiLayoutSpan));
    if (!spans) abort();
    for (uint32_t i = 0u; i < n; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        spans[i].off  = agg->field_offsets ? agg->field_offsets[i] : 0u;
        spans[i].size = fl.size;
        spans[i].idx  = i;
    }
    if (n > 1u) qsort(spans, n, sizeof(CabiLayoutSpan), cmp_cabi_layout_span);
    return spans;
}

static bool agg_has_gaps_rec(const PirModule *mod, const PirTargetSpec *target,
                             PirType ty, bool include_unions, int8_t *cache) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) return false;
    uint32_t aid = ty.u.agg_id;
    if (cache && cache[aid] >= 0) return cache[aid] != 0;
    const PirAggDef *agg = &mod->agg_types.data[aid];
    bool res = false;
    if (agg->kind == PIR_AGG_UNION) {
        res = include_unions;
    } else if (agg->kind == PIR_AGG_ARRAY) {
        if (agg->array_len > 0u) {
            PirTypeLayout el = pir_type_layout(mod, target, agg->elem_type);
            PirTypeLayout al = pir_type_layout(mod, target, ty);
            uint64_t stride = (al.stride > 0u) ? al.stride : el.size;
            if (stride > el.size || al.size > stride * agg->array_len) res = true;
            else res = agg_has_gaps_rec(mod, target, agg->elem_type, include_unions, cache);
        }
    } else if (agg->kind == PIR_AGG_LAYOUT) {
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        uint32_t n = agg->field_count;
        CabiLayoutSpan stack_spans[32];
        CabiLayoutSpan *spans = cabi_sort_layout_spans(mod, target, agg, stack_spans, 32u);
        uint64_t pos = 0u;
        for (uint32_t k = 0u; k < n; ++k) {
            bool overlaps = (k > 0u && spans[k].off < pos) ||
                            (k + 1u < n && spans[k + 1u].off < spans[k].off + spans[k].size);
            if (spans[k].off > pos ||
                (!overlaps && agg_has_gaps_rec(mod, target, agg->fields[spans[k].idx], include_unions, cache))) {
                res = true;
                break;
            }
            if (spans[k].off + spans[k].size > pos) pos = spans[k].off + spans[k].size;
        }
        if (!res && pos < ly.size) res = true;
        if (spans != stack_spans) free(spans);
    } else {
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        uint64_t pos = 0u;
        for (uint32_t i = 0u; i < agg->field_count; ++i) {
            PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
            uint64_t foff = (agg->kind == PIR_AGG_STRUCT) ? pir_abi_align_up(pos, fl.align) : pos;
            if (foff != pos || agg_has_gaps_rec(mod, target, agg->fields[i], include_unions, cache)) {
                res = true;
                break;
            }
            pos = foff + fl.size;
        }
        if (!res && pos < ly.size) res = true;
    }
    if (cache) cache[aid] = res ? 1 : 0;
    return res;
}

static bool agg_has_padding(const PirModule *mod, const PirTargetSpec *target,
                            PirType ty, bool include_unions) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || mod->agg_types.len == 0u) return false;
    int8_t stack_cache[64];
    int8_t *cache = (mod->agg_types.len <= 64u) ? stack_cache : (int8_t *)malloc(mod->agg_types.len);
    if (!cache) abort();
    memset(cache, -1, mod->agg_types.len);
    bool r = agg_has_gaps_rec(mod, target, ty, include_unions, cache);
    if (cache != stack_cache) free(cache);
    return r;
}

static void emit_zero_range(PirModule *mod, const PirTargetSpec *target,
                            PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                            PirValueId base, uint64_t off, uint64_t len, PirType idx_ty,
                            uint32_t ln, uint32_t lc) {
    if (len == 0u) return;
    PirValueId dp = pir_emit_ptr_add_const(mod, fn, blk, out, base, off, target, ln, lc);
    pir_lower_emit_memop(mod, fn, out, PIR_OP_MEMSET, 1u,
                         pir_op_val(dp, pir_type_scalar(PIR_SCALAR_PTR)),
                         pir_op_imm_i(0u, false, pir_type_scalar(PIR_SCALAR_I8)),
                         len, idx_ty, ln, lc);
}

static void emit_zero_implicit_gaps_rec(PirModule *mod, const PirTargetSpec *target,
                                        PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                        PirValueId base, PirType ty, uint64_t base_off,
                                        PirType idx_ty, uint32_t ln, uint32_t lc,
                                        int8_t *gap_cache) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) return;
    if (!agg_has_gaps_rec(mod, target, ty, false, gap_cache)) return;
    const PirAggDef *agg = &mod->agg_types.data[ty.u.agg_id];
    PirTypeLayout ly = pir_type_layout(mod, target, ty);
    if (agg->kind == PIR_AGG_UNION) {
        return;
    }
    if (agg->kind == PIR_AGG_ARRAY) {
        PirTypeLayout el = pir_type_layout(mod, target, agg->elem_type);
        uint64_t stride = (ly.stride > 0u) ? ly.stride : el.size;
        bool elem_gaps  = agg_has_gaps_rec(mod, target, agg->elem_type, false, gap_cache);
        bool stride_gap = (stride > el.size);
        if (elem_gaps || stride_gap) {
            for (uint64_t i = 0u; i < agg->array_len; ++i) {
                uint64_t eoff = base_off + i * stride;
                if (elem_gaps) {
                    emit_zero_implicit_gaps_rec(mod, target, fn, blk, out, base, agg->elem_type,
                                                eoff, idx_ty, ln, lc, gap_cache);
                }
                if (stride_gap) {
                    emit_zero_range(mod, target, fn, blk, out, base,
                                    eoff + el.size, stride - el.size, idx_ty, ln, lc);
                }
            }
        }
        uint64_t used = stride * agg->array_len;
        if (ly.size > used) {
            emit_zero_range(mod, target, fn, blk, out, base, base_off + used, ly.size - used, idx_ty, ln, lc);
        }
        return;
    }
    if (agg->kind == PIR_AGG_LAYOUT) {
        uint32_t n = agg->field_count;
        CabiLayoutSpan stack_spans[32];
        CabiLayoutSpan *spans = cabi_sort_layout_spans(mod, target, agg, stack_spans, 32u);
        uint64_t pos = 0u;
        for (uint32_t k = 0u; k < n; ++k) {
            bool overlaps = (k > 0u && spans[k].off < pos) ||
                            (k + 1u < n && spans[k + 1u].off < spans[k].off + spans[k].size);
            if (spans[k].off > pos) {
                emit_zero_range(mod, target, fn, blk, out, base, base_off + pos, spans[k].off - pos,
                                idx_ty, ln, lc);
            }
            if (!overlaps) {
                emit_zero_implicit_gaps_rec(mod, target, fn, blk, out, base, agg->fields[spans[k].idx],
                                            base_off + spans[k].off, idx_ty, ln, lc, gap_cache);
            }
            if (spans[k].off + spans[k].size > pos) pos = spans[k].off + spans[k].size;
        }
        if (ly.size > pos) {
            emit_zero_range(mod, target, fn, blk, out, base, base_off + pos, ly.size - pos, idx_ty, ln, lc);
        }
        if (spans != stack_spans) free(spans);
        return;
    }
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < agg->field_count; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        uint64_t foff = (agg->kind == PIR_AGG_STRUCT) ? pir_abi_align_up(pos, fl.align) : pos;
        if (foff > pos) {
            emit_zero_range(mod, target, fn, blk, out, base, base_off + pos, foff - pos, idx_ty, ln, lc);
        }
        emit_zero_implicit_gaps_rec(mod, target, fn, blk, out, base, agg->fields[i],
                                    base_off + foff, idx_ty, ln, lc, gap_cache);
        if (foff + fl.size > pos) pos = foff + fl.size;
    }
    if (ly.size > pos) {
        emit_zero_range(mod, target, fn, blk, out, base, base_off + pos, ly.size - pos, idx_ty, ln, lc);
    }
}

static void emit_zero_implicit_gaps(PirModule *mod, const PirTargetSpec *target,
                                    PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                    PirValueId base, PirType ty, uint64_t base_off,
                                    PirType idx_ty, uint32_t ln, uint32_t lc) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || mod->agg_types.len == 0u) return;
    int8_t stack_cache[64];
    int8_t *cache = (mod->agg_types.len <= 64u) ? stack_cache : (int8_t *)malloc(mod->agg_types.len);
    if (!cache) abort();
    memset(cache, -1, mod->agg_types.len);
    emit_zero_implicit_gaps_rec(mod, target, fn, blk, out, base, ty, base_off, idx_ty, ln, lc, cache);
    if (cache != stack_cache) free(cache);
}

static bool target_uses_group_words(const PirTargetSpec *target) {
    if (!target) return false;
    return target->arch == PIR_ARCH_AVR || target->arch == PIR_ARCH_MSP430 ||
           target->arch == PIR_ARCH_PIC18 || target->arch == PIR_ARCH_PIC16 ||
           target->arch == PIR_ARCH_I8051 || target->arch == PIR_ARCH_Z80 ||
           target->arch == PIR_ARCH_STM8 || pir_arch_is_mos65(target->arch) ||
           target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_THUMB1 ||
           target->arch == PIR_ARCH_ARM32 ||
           target->arch == PIR_ARCH_SPARC64 || target->arch == PIR_ARCH_PPC64;
}

/* Single source of truth for applying PirAbiArgInfo metadata to params and call args. */
static void apply_param_abi_meta(const PirTargetSpec *target, PirParamDecl *p,
                                 const PirAbiArgInfo *info, uint32_t reg_idx) {
    p->abi_byval_size  = 0u;
    p->abi_byval_align = 0u;
    p->abi_stack_align = 0u;
    p->abi_force_stack = false;
    p->abi_group_words = 0u;
    if (info->kind == PIR_ABI_INDIRECT) {
        p->abi_byval_size  = info->stack_byval_size;
        p->abi_byval_align = info->stack_byval_align;
    } else {
        if (reg_idx == 0u && info->stack_align > 0u) {
            p->abi_stack_align = info->stack_align;
        }
        if (reg_idx == 0u && info->reg_count > 1u && target_uses_group_words(target)) {
            p->abi_group_words = (uint8_t)info->reg_count;
        }
        if (info->force_stack) {
            p->abi_force_stack = true;
        }
    }
}

static void apply_call_abi_meta(const PirTargetSpec *target, PirOperand *op,
                                const PirAbiArgInfo *info,
                                uint32_t reg_idx, bool is_va_byval) {
    op->call_byval_size     = 0u;
    op->call_byval_align    = 0u;
    op->call_stack_align    = 0u;
    op->call_force_stack    = false;
    op->call_group_words    = 0u;
    if (info->kind == PIR_ABI_INDIRECT) {
        op->call_byval_size  = info->stack_byval_size;
        op->call_byval_align = info->stack_byval_align;
    } else {
        if (reg_idx == 0u && info->stack_align > 0u) {
            op->call_stack_align = info->stack_align;
        }
        if (reg_idx == 0u && target_uses_group_words(target) &&
            (info->reg_count > 1u ||
             (target->arch == PIR_ARCH_AVR && is_va_byval && info->reg_count == 1u &&
              info->regs[0].kind == PIR_TYPE_SCALAR &&
              info->regs[0].u.scalar == PIR_SCALAR_I8))) {
            op->call_group_words = (uint8_t)info->reg_count;
        }
        if (info->force_stack) {
            op->call_force_stack = true;
        }
    }
}

/* Caller-side packing of a byval(@T) pointer into either DIRECT regs or INDIRECT stack copy. */
static void pack_byval_arg(PirModule *mod, const PirTargetSpec *target,
                           PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                           PirInstIdVec *entry_allocas,
                           PirOperand src_ptr, PirType agg_ty, const PirAbiArgInfo *info,
                           bool is_va_byval, PirOperandVec *call_args, uint32_t ln, uint32_t lc) {
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti8    = pir_type_scalar(PIR_SCALAR_I8);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);

    src_ptr = clear_call_meta(src_ptr);

    if (info->kind == PIR_ABI_INDIRECT) {
        /* Caller-side copy guarantees isolation (even when aliasing retbuf!). */
        uint32_t cp_al = ly.align > 0u ? ly.align : 1u;
        PirValueId cp_v = pir_fn_emit_entry_alloca(mod, fn, "byv_cp",
                                                   ly.size > 0u ? ly.size : 1u,
                                                   cp_al, ln, lc, entry_allocas);
        pir_lower_emit_memop(mod, fn, out, PIR_OP_MEMCPY, cp_al,
                             pir_op_val(cp_v, tptr), src_ptr, ly.size, idx_ty, ln, lc);

        PirOperand ptr_op = pir_op_val(cp_v, tptr);
        apply_call_abi_meta(target, &ptr_op, info, 0u, false);
        PIR_VEC_PUSH(call_args, ptr_op);
        return;
    }

    /* DIRECT: unpack into 1..4 scalar/vector registers. Use staging buffer if size < reg_bytes,
     * under-aligned, or aggregate contains padding bytes. */
    if (info->reg_count == 0u) return;
    uint64_t reg_bytes = 0u;
    uint32_t max_al    = 1u;
    reg_bundle_info(mod, target, info, &reg_bytes, &max_al);

    bool has_gap = agg_has_padding(mod, target, agg_ty, false);
    bool ppc64_be_rjust = (target->arch == PIR_ARCH_PPC64 && target->is_big_endian &&
                           info->reg_count == 1u &&
                           info->regs[0].kind == PIR_TYPE_SCALAR &&
                           info->regs[0].u.scalar == PIR_SCALAR_I64 &&
                           ly.size > 0u && ly.size < 8u);
    PirValueId load_base_v = PIR_INVALID_ID;
    uint32_t load_base_al = ly.align > 0u ? ly.align : 1u;
    if (ly.size < reg_bytes || ly.align < max_al || has_gap) {
        uint64_t stg_sz = (ly.size > reg_bytes) ? ly.size : reg_bytes;
        uint32_t stg_al = (ly.align > max_al) ? ly.align : max_al;
        PirValueId stg_v = pir_fn_emit_entry_alloca(mod, fn, "byv_st",
                                                    stg_sz, stg_al, ln, lc, entry_allocas);
        if (ly.size < reg_bytes) {
            pir_lower_emit_memop(mod, fn, out, PIR_OP_MEMSET, stg_al,
                                 pir_op_val(stg_v, tptr), pir_op_imm_i(0u, false, ti8),
                                 stg_sz, idx_ty, ln, lc);
        }
        uint64_t copy_sz = (ly.size < stg_sz) ? ly.size : stg_sz;
        uint64_t dst_off = ppc64_be_rjust ? (8u - ly.size) : 0u;
        if (copy_sz > 0u) {
            PirValueId dst_p = (dst_off > 0u)
                               ? pir_emit_ptr_add_const(mod, fn, blk, out, stg_v, dst_off, target, ln, lc)
                               : stg_v;
            uint32_t cp_al = clamp_field_align(stg_al, dst_off, ly.align > 0u ? ly.align : 1u);
            pir_lower_emit_memop(mod, fn, out, PIR_OP_MEMCPY, cp_al,
                                 pir_op_val(dst_p, tptr), src_ptr, copy_sz, idx_ty, ln, lc);
        }
        if (has_gap) {
            emit_zero_implicit_gaps(mod, target, fn, blk, out, stg_v, agg_ty, dst_off, idx_ty, ln, lc);
        }
        load_base_v  = stg_v;
        load_base_al = stg_al;
    } else {
        load_base_v = pir_lower_ptr_op_to_val(mod, fn, blk, out, src_ptr, ln, lc);
    }

    for (uint32_t k = 0u; k < info->reg_count; ++k) {
        PirTypeLayout rl = pir_type_layout(mod, target, info->regs[k]);
        uint64_t off = abi_reg_offset(mod, target, info, k);
        PirValueId lp = pir_emit_ptr_add_const(mod, fn, blk, out, load_base_v, off, target, ln, lc);
        PirValueId rv = pir_lower_emit_load(mod, fn, blk, out, info->regs[k], lp,
                                            clamp_field_align(load_base_al, off, rl.align), 0u,
                                            ln, lc, PIR_INVALID_ID);
        PirOperand vop = pir_op_val(rv, info->regs[k]);
        apply_call_abi_meta(target, &vop, info, k, is_va_byval);
        PIR_VEC_PUSH(call_args, vop);
    }
}

static PirOperand emit_indirect_arg_stage(PirModule *mod, const PirTargetSpec *target,
                                          PirFunction *fn, PirInstIdVec *out,
                                          PirInstIdVec *entry_allocas, PirOperand arg,
                                          PirType val_ty, const PirAbiArgInfo *info,
                                          const char *pfx, bool explicit_ty,
                                          uint32_t ln, uint32_t lc) {
    PirType tptr = pir_type_scalar(PIR_SCALAR_PTR);
    PirTypeLayout vly = pir_type_layout(mod, target, val_ty);
    uint32_t cp_al = vly.align > 0u ? vly.align : 1u;
    PirValueId cp_v = pir_fn_emit_entry_alloca(mod, fn, pfx,
                                               vly.size > 0u ? vly.size : 1u,
                                               cp_al, ln, lc, entry_allocas);
    pir_lower_emit_store(mod, fn, out, val_ty, clear_call_meta(arg), cp_v, cp_al, 0u, ln, lc);

    PirOperand ptr_op = pir_op_val(cp_v, tptr);
    if (explicit_ty) ptr_op.has_explicit_type = true;
    apply_call_abi_meta(target, &ptr_op, info, 0u, false);
    return ptr_op;
}

static void set_sysv_va_indirect_info(const PirTargetSpec *target, PirTypeLayout vly,
                                      PirAbiArgInfo *vinfo) {
    memset(vinfo, 0, sizeof(*vinfo));
    uint32_t mac_cap = (target->caps.max_simd_bits >= 256u)
                       ? (uint32_t)(target->caps.max_simd_bits / 8u) : 16u;
    vinfo->kind              = PIR_ABI_INDIRECT;
    vinfo->stack_byval_size  = vly.size;
    vinfo->stack_byval_align = (target->os == PIR_OS_MACOS &&
                                target->caps.max_simd_bits < vly.size * 8u &&
                                vly.align > mac_cap)
                               ? mac_cap : vly.align;
}

static void emit_va_reg_pads(PirOperandVec *new_ops, const PirAbiArgInfo *vinfo, PirType gp_pad) {
    for (uint32_t p = 0u; p < vinfo->pad_gp_before; ++p) {
        PirOperand pad = pir_op_imm_i(0u, false, gp_pad);
        pad.has_explicit_type = true;
        PIR_VEC_PUSH(new_ops, pad);
    }
    for (uint32_t p = 0u; p < vinfo->pad_fp_before; ++p) {
        PirOperand pad = pir_op_imm_f(0u, pir_type_scalar(PIR_SCALAR_F64));
        pad.has_explicit_type = true;
        PIR_VEC_PUSH(new_ops, pad);
    }
}

static void classify_va_byval_gp_only(const PirModule *mod, const PirTargetSpec *target,
                                      PirType agg_ty, PirAbiRegState *va_st,
                                      PirAbiArgInfo *vinfo, uint32_t word_bytes,
                                      uint64_t max_direct, uint32_t max_gp,
                                      uint32_t align_thresh, bool use_nat_align) {
    PirTypeLayout vly = pir_type_layout(mod, target, agg_ty);
    if (vly.size > max_direct) {
        memset(vinfo, 0, sizeof(*vinfo));
        vinfo->kind = PIR_ABI_INDIRECT;
        if (target->arch == PIR_ARCH_PPC64) {
            uint32_t nslots = (uint32_t)((vly.size + 7u) / 8u);
            uint32_t rem    = (va_st->gp_used < max_gp) ? (max_gp - va_st->gp_used) : 0u;
            uint32_t used   = (nslots < rem) ? nslots : rem;
            vinfo->stack_byval_size  = vly.size;
            vinfo->stack_byval_align = 8u;
            vinfo->gp_used           = used;
            va_st->gp_used          += used;
        } else {
            vinfo->gp_used = 1u;
            if (va_st->gp_used < max_gp) va_st->gp_used++;
        }
        return;
    }
    uint32_t nw = (uint32_t)((vly.size + (uint64_t)word_bytes - 1u) / (uint64_t)word_bytes);
    if (nw == 0u) nw = 1u;
    PirType wty = pir_type_scalar(word_bytes == 4u ? PIR_SCALAR_I32 : PIR_SCALAR_I64);
    memset(vinfo, 0, sizeof(*vinfo));
    vinfo->kind            = PIR_ABI_DIRECT;
    vinfo->reg_count       = nw;
    vinfo->gp_used         = nw;
    for (uint32_t w = 0u; w < nw; ++w) {
        vinfo->regs[w] = wty;
    }
    uint32_t va_al = use_nat_align ? pir_abi_natural_align(mod, target, agg_ty) : vly.align;
    if (align_thresh > 0u && va_al >= align_thresh) {
        if (va_st->gp_used < max_gp && (va_st->gp_used & 1u) != 0u) {
            va_st->gp_used++;
        }
        vinfo->stack_align = align_thresh;
    }
    va_st->gp_used += nw;
    if (va_st->gp_used > max_gp) va_st->gp_used = max_gp;
}

static bool rewrite_call_site(PirModule *mod, const PirTargetSpec *target,
                              PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                              PirInstIdVec *entry_allocas,
                              const PirInst *inst, const CabiPlan *plan,
                              const PirParamDecl *orig_params, bool is_variadic,
                              PirDiag *diag) {
    PirType tptr    = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti64    = pir_type_scalar(PIR_SCALAR_I64);
    PirType gp_pad  = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirType idx_ty  = gp_pad;
    uint32_t ln = inst->src_line, lc = inst->loc_idx;

    PirOperandVec new_ops = {0};
    PIR_VEC_PUSH(&new_ops, inst->operands[0]); /* callee symbol or fn_ptr */

    bool direct_retbuf = plan->has_retbuf && plan->ret_info.kind == PIR_ABI_DIRECT;
    PirOperand retbuf_out_ptr;
    memset(&retbuf_out_ptr, 0, sizeof(retbuf_out_ptr));

    uint32_t arg_start = 1u;
    if (plan->has_retbuf) {
        retbuf_out_ptr = inst->operands[1];
        if (!direct_retbuf) {
            PIR_VEC_PUSH(&new_ops, retbuf_out_ptr);
        }
        arg_start = 2u;
    }

    PirAbiRegState va_st = plan->end_reg_state;
    va_st.is_variadic = is_variadic;
    va_st.is_va_anon  = true;
    for (uint32_t i = arg_start; i < inst->operand_count; ++i) {
        uint32_t pi = i - 1u;
        PirOperand arg = inst->operands[i];
        if (pi < plan->orig_param_count) {
            if (!plan->param_infos) {
                PIR_VEC_PUSH(&new_ops, arg);
                continue;
            }
            const PirAbiArgInfo *info = &plan->param_infos[pi];
            for (uint32_t p = 0u; p < info->pad_gp_before; ++p) {
                PIR_VEC_PUSH(&new_ops, pir_op_imm_i(0u, false, gp_pad));
            }
            for (uint32_t p = 0u; p < info->pad_fp_before; ++p) {
                PIR_VEC_PUSH(&new_ops, pir_op_imm_f(0u, pir_type_scalar(PIR_SCALAR_F64)));
            }
            if (orig_params[pi].abi_kind == PIR_PARAM_BYVAL) {
                arg = clear_call_meta(arg);
                pack_byval_arg(mod, target, fn, blk, out, entry_allocas, arg, orig_params[pi].abi_type,
                               info, false, &new_ops, ln, lc);
            } else if (info->kind == PIR_ABI_INDIRECT) {
                PIR_VEC_PUSH(&new_ops,
                             emit_indirect_arg_stage(mod, target, fn, out, entry_allocas,
                                                     arg, orig_params[pi].type, info,
                                                     "ind_a", false, ln, lc));
            } else {
                apply_call_abi_meta(target, &arg, info, 0u, false);
                PIR_VEC_PUSH(&new_ops, arg);
            }
        } else if (is_variadic && arg.call_abi == PIR_PARAM_BYVAL) {
            /* Variadic byval(@T) argument at call site (e.g. printf(..., %p: byval(@Point))). */
            PirParamDecl vpd;
            memset(&vpd, 0, sizeof(vpd));
            vpd.abi_kind = PIR_PARAM_BYVAL;
            vpd.abi_type = arg.call_abi_type;
            vpd.type     = tptr;
            PirAbiArgInfo vinfo;
            PirAbiRegState darwin_va_st = { 0u, 0u, 0u, true, true };
            PirAbiRegState saved_va_st  = va_st;
            PirAbiRegState *va_st_ptr = (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS)
                                        ? &darwin_va_st : &va_st;
            if (!pir_abi_classify_param(mod, target, &vpd, va_st_ptr, &vinfo)) {
                pir_diag_error(diag, ln, 0u, "unsupported C ABI target for variadic byval argument");
                PIR_VEC_FREE(&new_ops);
                return false;
            }
            if (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS &&
                vinfo.kind == PIR_ABI_DIRECT) {
                PirTypeLayout vly = pir_type_layout(mod, target, vpd.abi_type);
                if (vinfo.fp_used > 0u &&
                    vinfo.regs[0].kind == PIR_TYPE_SCALAR &&
                    (vinfo.regs[0].u.scalar == PIR_SCALAR_F32 ||
                     vinfo.regs[0].u.scalar == PIR_SCALAR_F16)) {
                    /* Darwin ARM64 passes all variadic args on 8B stack slots without promoting
                     * aggregate f32 members to f64; pack raw aggregate bytes into i64 words. */
                    uint32_t nw = (vly.size <= 8u) ? 1u : 2u;
                    vinfo.reg_count = nw;
                    vinfo.fp_used   = 0u;
                    vinfo.gp_used   = nw;
                    for (uint32_t w = 0u; w < nw; ++w) {
                        vinfo.regs[w] = ti64;
                    }
                }
                vinfo.stack_align = (vly.align > 8u) ? ((vly.align > 16u) ? 16u : vly.align) : 0u;
            } else if (target->arch == PIR_ARCH_X86_64 && !pir_os_is_win_abi(target->os) &&
                       vinfo.kind == PIR_ABI_DIRECT) {
                PirTypeLayout vly = pir_type_layout(mod, target, vpd.abi_type);
                if (vly.size > 16u) {
                    /* SysV AMD64 §3.5.7: aggregates > 16 bytes (including 256-bit vector wrappers
                     * under AVX) in variadic positions ALWAYS pass in overflow_arg_area.
                     * Restore va_st so no GP/FP register is falsely consumed. */
                    va_st = saved_va_st;
                    set_sysv_va_indirect_info(target, vly, &vinfo);
                } else if (vinfo.fp_used > 0u) {
                    /* SysV AMD64: variadic aggregate f32 eightbytes must NOT undergo C default
                     * float->double promotion (cvtss2sd). Widen f32 pieces to v2f32 (or f64 when
                     * SIMD is disabled) so raw 32-bit float bits land in low XMM lane zero-padded. */
                    PirType widen_ty = (target->caps.max_simd_bits >= 64u)
                                       ? pir_type_vec(PIR_VEC_V2F32)
                                       : pir_type_scalar(PIR_SCALAR_F64);
                    for (uint32_t k = 0u; k < vinfo.reg_count; ++k) {
                        if (vinfo.regs[k].kind == PIR_TYPE_SCALAR &&
                            vinfo.regs[k].u.scalar == PIR_SCALAR_F32) {
                            vinfo.regs[k] = widen_ty;
                        }
                    }
                }
            } else if ((target->arch == PIR_ARCH_RV32 || target->arch == PIR_ARCH_RV32EC ||
                        target->arch == PIR_ARCH_THUMB2 ||
                        target->arch == PIR_ARCH_THUMB1 || target->arch == PIR_ARCH_ARM32) &&
                       vinfo.kind == PIR_ABI_DIRECT && vinfo.reg_count > 0u) {
                /* RV32 / RV32EC / AAPCS32 variadic byval: always passed in GP registers/stack (never FP regs). */
                va_st = saved_va_st;
                bool is_arm32 = !pir_arch_is_rv32(target->arch);
                uint32_t max_gp = is_arm32 ? 4u : (target->arch == PIR_ARCH_RV32EC ? 6u : 8u);
                uint32_t al_th  = (target->arch == PIR_ARCH_RV32EC) ? 0u : 8u;
                classify_va_byval_gp_only(mod, target, vpd.abi_type, &va_st, &vinfo,
                                          4u, is_arm32 ? 16u : 8u, max_gp,
                                          al_th, is_arm32);
            } else if ((target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64 ||
                        target->arch == PIR_ARCH_SPARC64 ||
                        target->arch == PIR_ARCH_MIPS64 || target->arch == PIR_ARCH_PPC64 ||
                        (target->arch == PIR_ARCH_ARM64 && pir_os_is_win_abi(target->os))) &&
                       vinfo.kind == PIR_ABI_DIRECT && vinfo.reg_count > 0u) {
                /* 64-bit LP64 / Win64 ARM64 variadic byval: always passed in GP registers/stack (never FP regs). */
                va_st = saved_va_st;
                uint32_t al_th = (target->arch == PIR_ARCH_PPC64 ||
                                  target->arch == PIR_ARCH_MIPS64 ||
                                  (target->arch == PIR_ARCH_ARM64 && pir_os_is_win_abi(target->os)))
                                 ? 0u : 16u;
                uint32_t max_gp = (target->arch == PIR_ARCH_SPARC64) ? 6u : 8u;
                classify_va_byval_gp_only(mod, target, vpd.abi_type, &va_st, &vinfo,
                                          8u, 16u, max_gp, al_th, false);
            } else if ((target->arch == PIR_ARCH_MIPS64 || target->arch == PIR_ARCH_PPC64) &&
                       vinfo.kind == PIR_ABI_INDIRECT && vinfo.stack_byval_size > 0u) {
                /* MIPS64 N64 & PPC64 ELFv2 variadic byval args use uniform 8-byte slot homing
                 * matching pir_abi_plan_va_arg, interp.c, and backend ISel. */
                vinfo.stack_byval_align = 8u;
                vinfo.pad_gp_before     = 0u;
            } else if (target->arch == PIR_ARCH_ARM64 && target->os != PIR_OS_MACOS && !pir_os_is_win_abi(target->os)) {
                emit_va_reg_pads(&new_ops, &vinfo, ti64);
            }
            arg.call_abi          = PIR_PARAM_NORMAL;
            arg.has_explicit_type = false;
            pack_byval_arg(mod, target, fn, blk, out, entry_allocas, arg, vpd.abi_type, &vinfo, true, &new_ops, ln, lc);
        } else {
            if (is_variadic) {
                /* C99 default argument promotions:
                 * - variadic scalar f32 promotes to f64
                 * - variadic scalar i8 (and i16 when ptr_bytes >= 4) promotes to i32 (or i16 on 16-bit targets)
                 *   using SEXT if tagged signext, otherwise ZEXT. */
                if (arg.type.kind == PIR_TYPE_SCALAR && arg.type.u.scalar == PIR_SCALAR_F32) {
                    PirType tf64_p = pir_type_scalar(PIR_SCALAR_F64);
                    if (arg.kind == PIR_OPER_IMM_FLOAT) {
                        uint32_t f32b = (uint32_t)(arg.u.imm_float.bits & UINT32_MAX);
                        float fv = 0.0f;
                        memcpy(&fv, &f32b, sizeof(fv));
                        double dv = (double)fv;
                        uint64_t f64b = 0u;
                        memcpy(&f64b, &dv, sizeof(f64b));
                        arg = pir_op_imm_f(f64b, tf64_p);
                        arg.has_explicit_type = true;
                    } else {
                        PirValueId extv = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_FPEXT, tf64_p,
                                                            clear_call_meta(arg), ln, lc, PIR_INVALID_ID);
                        arg = pir_op_val(extv, tf64_p);
                        arg.has_explicit_type = true;
                    }
                } else if (arg.type.kind == PIR_TYPE_SCALAR &&
                           (arg.type.u.scalar == PIR_SCALAR_I8 ||
                            (arg.type.u.scalar == PIR_SCALAR_I16 && target->ptr_bytes >= 4u))) {
                    PirType prom_ty = pir_type_scalar((target->ptr_bytes >= 4u) ? PIR_SCALAR_I32 : PIR_SCALAR_I16);
                    bool is_sext = (arg.call_attrs & PIR_PATTR_SIGNEXT) != 0u;
                    if (arg.kind == PIR_OPER_IMM_INT) {
                        uint64_t raw = arg.u.imm_int.is_negative
                                       ? (UINT64_C(0) - arg.u.imm_int.lo)
                                       : arg.u.imm_int.lo;
                        uint64_t mask = (arg.type.u.scalar == PIR_SCALAR_I8) ? 0xFFu : 0xFFFFu;
                        raw &= mask;
                        if (is_sext) {
                            int64_t sv = (arg.type.u.scalar == PIR_SCALAR_I8)
                                         ? (int64_t)(int8_t)raw
                                         : (int64_t)(int16_t)raw;
                            arg = (sv < 0)
                                  ? pir_op_imm_i((uint64_t)(-sv), true, prom_ty)
                                  : pir_op_imm_i((uint64_t)sv, false, prom_ty);
                        } else {
                            arg = pir_op_imm_i(raw, false, prom_ty);
                        }
                        arg.has_explicit_type = true;
                    } else if (arg.kind == PIR_OPER_UNDEF) {
                        arg.type = prom_ty;
                        arg.has_explicit_type = true;
                        arg.call_attrs = 0u;
                    } else {
                        PirOpcode ext_op = is_sext ? PIR_OP_SEXT : PIR_OP_ZEXT;
                        PirValueId extv = pir_lower_emit_un(mod, fn, blk, out, ext_op, prom_ty,
                                                            clear_call_meta(arg), ln, lc, PIR_INVALID_ID);
                        arg = pir_op_val(extv, prom_ty);
                        arg.has_explicit_type = true;
                    }
                    arg.call_attrs = 0u;
                } else {
                    arg.call_attrs = 0u;
                }
                PirParamDecl vpd;
                memset(&vpd, 0, sizeof(vpd));
                vpd.abi_kind = PIR_PARAM_NORMAL;
                vpd.type     = arg.type;
                PirAbiArgInfo vinfo;
                bool sysv_va_v256 = (target->arch == PIR_ARCH_X86_64 &&
                                     !pir_os_is_win_abi(target->os) &&
                                     arg.type.kind == PIR_TYPE_VECTOR &&
                                     pir_vec_bits(arg.type.u.vec) > 128u);
                bool classified = false;
                if (sysv_va_v256) {
                    /* SysV AMD64 §3.5.7: 256-bit vectors in variadic positions are ALWAYS passed
                     * in overflow_arg_area (never ymm0..ymm7), even when AVX is enabled. */
                    PirTypeLayout vly = pir_type_layout(mod, target, arg.type);
                    set_sysv_va_indirect_info(target, vly, &vinfo);
                    classified = true;
                } else {
                    classified = pir_abi_classify_param(mod, target, &vpd, &va_st, &vinfo);
                    if (classified && target->arch == PIR_ARCH_MIPS64 &&
                        vinfo.kind == PIR_ABI_DIRECT) {
                        /* MIPS64 N64 variadic args: never emit synthetic GP pad args into the
                         * variadic list (mips64_isel aligns variadic v128 directly; i128 and
                         * scalarized vectors stay 8B). */
                        vinfo.pad_gp_before = 0u;
                        if ((arg.type.kind != PIR_TYPE_VECTOR || target->caps.max_simd_bits < 128u) &&
                            vinfo.stack_align > 8u) {
                            vinfo.stack_align = 0u;
                        }
                    }
                }
                if (target->arch == PIR_ARCH_ARM64 && pir_os_is_win_abi(target->os) &&
                    arg.type.kind == PIR_TYPE_VECTOR && pir_vec_bits(arg.type.u.vec) == 128u) {
                    /* Win64 ARM64 passes variadic 128-bit vectors across two consecutive 64-bit GP/stack slots. */
                    PirValueId slot_v = pir_fn_emit_entry_alloca(mod, fn, "w64va_v", 16u, 16u,
                                                                 ln, lc, entry_allocas);
                    pir_lower_emit_store(mod, fn, out, arg.type, clear_call_meta(arg), slot_v, 16u, 0u, ln, lc);

                    for (uint32_t w = 0u; w < 2u; ++w) {
                        PirValueId lptr = pir_emit_ptr_add_const(mod, fn, blk, out, slot_v,
                                                                 (uint64_t)w * 8u, target, ln, lc);
                        PirValueId lv = pir_lower_emit_load(mod, fn, blk, out, ti64, lptr, 8u, 0u,
                                                            ln, lc, PIR_INVALID_ID);
                        PirOperand vw_op = pir_op_val(lv, ti64);
                        vw_op.has_explicit_type = true;
                        PIR_VEC_PUSH(&new_ops, vw_op);
                    }
                    continue;
                }
                if (classified) {
                    if (vinfo.kind == PIR_ABI_INDIRECT) {
                        arg = emit_indirect_arg_stage(mod, target, fn, out, entry_allocas,
                                                      arg, arg.type, &vinfo,
                                                      "va_ind", true, ln, lc);
                    } else if (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS) {
                        if ((arg.type.kind == PIR_TYPE_SCALAR && arg.type.u.scalar == PIR_SCALAR_I128) ||
                            (arg.type.kind == PIR_TYPE_VECTOR &&
                             target->caps.max_simd_bits >= 128u &&
                             pir_vec_bits(arg.type.u.vec) >= 128u)) {
                            arg.call_stack_align = 16u;
                        }
                    } else if (target->arch == PIR_ARCH_ARM64 && pir_os_is_win_abi(target->os)) {
                        /* Win64 ARM64: flat 8B-aligned GP/stack homing for variadic args (no GP pads). */
                    } else {
                        emit_va_reg_pads(&new_ops, &vinfo, gp_pad);
                        apply_call_abi_meta(target, &arg, &vinfo, 0u, false);
                    }
                }
            }
            PIR_VEC_PUSH(&new_ops, arg);
        }
    }

    PirInst call = *inst;
    call.operand_count = new_ops.len;
    call.operands      = pir_alloc_ops(mod, new_ops.len);
    memcpy(call.operands, new_ops.data, new_ops.len * sizeof(PirOperand));
    PIR_VEC_FREE(&new_ops);

    if (direct_retbuf && plan->ret_info.reg_count == 0u) {
        call.ty            = pir_type_scalar(PIR_SCALAR_VOID);
        call.results[0]    = PIR_INVALID_ID;
        call.results[1]    = PIR_INVALID_ID;
        call.extra_results = NULL;
        call.result_count  = 0u;
        pir_fn_append_inst(fn, out, call);
    } else if (direct_retbuf) {
        uint32_t rc = plan->ret_info.reg_count;
        call.ty            = plan->ret_info.regs[0];
        call.results[0]    = PIR_INVALID_ID;
        call.results[1]    = PIR_INVALID_ID;
        call.extra_results = NULL;
        call.result_count  = 0u;
        if (rc > 2u) {
            pir_inst_alloc_results(mod, &call, rc);
        }
        for (uint32_t k = 0u; k < rc; ++k) {
            PirType rty = plan->ret_info.regs[k];
            PirValueId rv = pir_fn_new_val(mod, fn, "rb_rv", rty, blk, PIR_INVALID_ID, k);
            pir_inst_set_result(&call, k, rv);
        }
        pir_fn_append_inst(fn, out, call);

        PirTypeLayout ly = pir_type_layout(mod, target, plan->retbuf_agg_ty);
        PirValueId rb_out_v = pir_lower_ptr_op_to_val(mod, fn, blk, out, retbuf_out_ptr, ln, lc);
        if (target->arch == PIR_ARCH_PPC32 && rc == 2u && ly.size > 4u && ly.size < 8u) {
            /* PPC32 SVR4 big-endian 5/6/7-byte structs are right-justified across r3:r4. */
            PirValueId stg_v = pir_fn_emit_entry_alloca(mod, fn, "rb_st", 8u, 4u, ln, lc, entry_allocas);
            PirType r0_ty = plan->ret_info.regs[0];
            PirType r1_ty = plan->ret_info.regs[1];
            pir_lower_emit_store(mod, fn, out, r0_ty,
                                 pir_op_val(pir_inst_result(&call, 0u), r0_ty), stg_v, 4u, 0u, ln, lc);
            PirValueId stg4 = pir_emit_ptr_add_const(mod, fn, blk, out, stg_v, 4u, target, ln, lc);
            pir_lower_emit_store(mod, fn, out, r1_ty,
                                 pir_op_val(pir_inst_result(&call, 1u), r1_ty), stg4, 4u, 0u, ln, lc);
            PirValueId sp = pir_emit_ptr_add_const(mod, fn, blk, out, stg_v, 8u - ly.size, target, ln, lc);
            pir_lower_emit_memop(mod, fn, out, PIR_OP_MEMCPY, 1u,
                                 pir_op_val(rb_out_v, tptr), pir_op_val(sp, tptr), ly.size, idx_ty, ln, lc);
        } else {
            uint32_t base_al = ly.align > 0u ? ly.align : 1u;
            for (uint32_t k = 0u; k < rc; ++k) {
                PirType rty = plan->ret_info.regs[k];
                uint64_t roff = abi_reg_offset(mod, target, &plan->ret_info, k);
                if (roff >= ly.size) continue;
                PirTypeLayout rl = pir_type_layout(mod, target, rty);
                PirValueId rv = pir_inst_result(&call, k);
                if (roff + rl.size <= ly.size) {
                    uint32_t st_al = clamp_field_align(base_al, roff, rl.align);
                    PirValueId dp = pir_emit_ptr_add_const(mod, fn, blk, out, rb_out_v, roff, target, ln, lc);
                    pir_lower_emit_store(mod, fn, out, rty, pir_op_val(rv, rty), dp, st_al, 0u, ln, lc);
                } else {
                    PirValueId stg_v = pir_fn_emit_entry_alloca(mod, fn, "rb_st",
                                                                rl.size, rl.align, ln, lc, entry_allocas);
                    pir_lower_emit_store(mod, fn, out, rty, pir_op_val(rv, rty), stg_v, rl.align, 0u, ln, lc);
                    uint64_t copy_sz = ly.size - roff;
                    /* On big-endian targets (e.g., SysV PPC32 SVR4 1..3-byte struct returned in r3),
                     * a single integer-register return is right-justified in the register, so its
                     * bytes occupy the trailing bytes of stg_v at offset (rl.size - copy_sz). */
                    uint64_t src_off = (rc == 1u && target->is_big_endian &&
                                        target->arch != PIR_ARCH_SPARC64 &&
                                        target->arch != PIR_ARCH_MIPS64 &&
                                        roff == 0u && copy_sz < rl.size &&
                                        rty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(rty.u.scalar))
                                       ? (rl.size - copy_sz) : 0u;
                    PirValueId sp = pir_emit_ptr_add_const(mod, fn, blk, out, stg_v, src_off, target, ln, lc);
                    PirValueId dp = pir_emit_ptr_add_const(mod, fn, blk, out, rb_out_v, roff, target, ln, lc);
                    pir_lower_emit_memop(mod, fn, out, PIR_OP_MEMCPY, 1u,
                                         pir_op_val(dp, tptr), pir_op_val(sp, tptr), copy_sz, idx_ty, ln, lc);
                }
            }
        }
    } else {
        pir_fn_append_inst(fn, out, call);
    }
    return true;
}

static void populate_cabi_ret(const PirModule *mod, const PirTargetSpec *target,
                              const CabiPlan *plan, PirCabiRetInfo *out) {
    if (!plan->has_retbuf) return;
    memset(out, 0, sizeof(*out));
    if (plan->ret_info.kind == PIR_ABI_DIRECT) {
        out->kind = PIR_CABI_RET_NONE;
        return;
    }
    /* PIR_ABI_INDIRECT: delegate hidden-sret cabi_ret metadata to shared helper. */
    PirTypeLayout ly = pir_type_layout(mod, target, plan->retbuf_agg_ty);
    pir_abi_set_hidden_sret_cabi(target, ly.size, ly.align, out);
}

typedef PIR_VEC(PirParamDecl) PirParamDeclVec;

static void append_pad_params(PirModule *mod, PirFunction *defined_fn, PirParamDeclVec *np,
                              uint32_t count, PirType ty, const char *pfx) {
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    for (uint32_t p = 0u; p < count; ++p) {
        PirParamDecl pad;
        memset(&pad, 0, sizeof(pad));
        pad.type     = ty;
        pad.abi_type = tvoid;
        pad.val_id   = PIR_INVALID_ID;
        if (defined_fn) {
            pad.val_id = pir_fn_new_val(mod, defined_fn, pfx, ty,
                                        PIR_INVALID_ID, PIR_INVALID_ID, np->len);
            pad.name   = defined_fn->values.data[pad.val_id].name;
        }
        PIR_VEC_PUSH(np, pad);
    }
}

static void rewrite_param_decls(PirModule *mod, const PirTargetSpec *target, const CabiPlan *plan,
                                PirParamDecl **params_io, uint32_t *count_io,
                                PirType *ret_ty_io, PirType **ret_types_io, uint32_t *ret_count_io,
                                PirCabiRetInfo *cabi_ret_io,
                                PirFunction *defined_fn) {
    PirParamDecl *old_p = *params_io;
    uint32_t old_n      = *count_io;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType gp_pad = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirType tf64   = pir_type_scalar(PIR_SCALAR_F64);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);

    populate_cabi_ret(mod, target, plan, cabi_ret_io);

    PirParamDeclVec np = {0};
    bool direct_retbuf = plan->has_retbuf && plan->ret_info.kind == PIR_ABI_DIRECT;
    uint32_t start = 0u;
    if (plan->has_retbuf) {
        if (direct_retbuf) {
            pir_set_ret_types(mod, ret_ty_io, ret_types_io, ret_count_io,
                              plan->ret_info.regs, plan->ret_info.reg_count);
        } else {
            PirParamDecl sret = old_p[0];
            sret.abi_kind = PIR_PARAM_NORMAL;
            sret.abi_type = tvoid;
            sret.type     = tptr;
            PIR_VEC_PUSH(&np, sret);
        }
        start = 1u;
    }

    for (uint32_t i = start; i < old_n; ++i) {
        const PirAbiArgInfo *info = &plan->param_infos[i];
        append_pad_params(mod, defined_fn, &np, info->pad_gp_before, gp_pad, "abi_pad");
        append_pad_params(mod, defined_fn, &np, info->pad_fp_before, tf64, "abi_fpad");
        if (old_p[i].abi_kind == PIR_PARAM_BYVAL) {
            if (info->kind == PIR_ABI_INDIRECT) {
                PirParamDecl p = old_p[i];
                p.abi_kind = PIR_PARAM_NORMAL;
                p.abi_type = tvoid;
                p.type     = tptr;
                apply_param_abi_meta(target, &p, info, 0u);
                PIR_VEC_PUSH(&np, p);
            } else {
                for (uint32_t k = 0u; k < info->reg_count; ++k) {
                    PirParamDecl rp;
                    memset(&rp, 0, sizeof(rp));
                    rp.type     = info->regs[k];
                    rp.abi_type = tvoid;
                    rp.val_id   = PIR_INVALID_ID;
                    apply_param_abi_meta(target, &rp, info, k);
                    if (defined_fn) {
                        rp.val_id = pir_fn_new_val(mod, defined_fn, "abi_a", info->regs[k],
                                                   PIR_INVALID_ID, PIR_INVALID_ID, np.len);
                        rp.name   = defined_fn->values.data[rp.val_id].name;
                    }
                    PIR_VEC_PUSH(&np, rp);
                }
            }
        } else if (info->kind == PIR_ABI_INDIRECT) {
            PirParamDecl p = old_p[i];
            p.abi_kind = PIR_PARAM_NORMAL;
            p.abi_type = tvoid;
            p.type     = tptr;
            apply_param_abi_meta(target, &p, info, 0u);
            p.val_id   = PIR_INVALID_ID;
            if (defined_fn) {
                p.val_id = pir_fn_new_val(mod, defined_fn, "abi_ip", tptr,
                                          PIR_INVALID_ID, PIR_INVALID_ID, np.len);
                p.name   = defined_fn->values.data[p.val_id].name;
            }
            PIR_VEC_PUSH(&np, p);
        } else {
            PirParamDecl p = old_p[i];
            apply_param_abi_meta(target, &p, info, 0u);
            PIR_VEC_PUSH(&np, p);
        }
    }

    if (defined_fn) {
        for (uint32_t k = 0u; k < np.len; ++k) {
            if (np.data[k].val_id < defined_fn->values.len) {
                defined_fn->values.data[np.data[k].val_id].param_index = k;
            }
        }
    }

    *count_io = np.len;
    if (np.len > 0u) {
        *params_io = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, np.len);
        memcpy(*params_io, np.data, np.len * sizeof(PirParamDecl));
    } else {
        *params_io = NULL;
    }
    PIR_VEC_FREE(&np);
}

static void rewrite_defined_callee(PirModule *mod, const PirTargetSpec *target,
                                   PirFunction *fn, const CabiPlan *plan) {
    if (!plan->needs_rewrite) return;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti8    = pir_type_scalar(PIR_SCALAR_I8);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t ln    = fn->src_line;

    /* Save original params before mutating fn->params. */
    PirParamDecl *old_params = fn->params;
    uint32_t old_count       = fn->param_count;

    rewrite_param_decls(mod, target, plan, &fn->params, &fn->param_count,
                        &fn->ret_type, &fn->ret_types, &fn->ret_count, &fn->cabi_ret, fn);

    PirInstIdVec prologue = {0};
    bool direct_retbuf = plan->has_retbuf && plan->ret_info.kind == PIR_ABI_DIRECT;
    PirValueId retbuf_local = PIR_INVALID_ID;
    PirValueId retbuf_stg   = PIR_INVALID_ID;
    uint32_t   retbuf_al    = 1u;
    bool       ppc32_rjust_pair = false;
    bool       ppc32_inline_stg = false;
    if (direct_retbuf) {
        PirTypeLayout ly = pir_type_layout(mod, target, plan->retbuf_agg_ty);
        uint64_t reg_bytes = 0u;
        uint32_t max_al    = 1u;
        reg_bundle_info(mod, target, &plan->ret_info, &reg_bytes, &max_al);

        uint64_t sz = ly.size > 0u ? ly.size : 1u;
        uint32_t al = ly.align > 0u ? ly.align : 1u;
        if (reg_bytes > sz) sz = reg_bytes;
        if (max_al > al)    al = max_al;

        ppc32_rjust_pair = (target->arch == PIR_ARCH_PPC32 &&
                            plan->ret_info.reg_count == 2u &&
                            ly.size > 4u && ly.size < 8u);
        if (ppc32_rjust_pair) {
            if (sz < 8u) sz = 8u;
            if (al < 4u) al = 4u;
            uint32_t agg_al = ly.align > 0u ? ly.align : 1u;
            ppc32_inline_stg = (((8u - ly.size) % agg_al) == 0u);
        }
        retbuf_al = al;

        retbuf_local = old_params[0].val_id;
        fn->values.data[retbuf_local].def_block   = 0u;
        fn->values.data[retbuf_local].param_index = 0u;
        if (ppc32_inline_stg) {
            retbuf_stg = pir_fn_new_val(mod, fn, "rb_stg", tptr, 0u, PIR_INVALID_ID, 0u);
            PirInst al_i = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, ln, 0u);
            al_i.imm_u64    = 8u;
            al_i.align      = al;
            al_i.results[0] = retbuf_stg;
            pir_fn_append_inst(fn, &prologue, al_i);
            pir_lower_emit_memop(mod, fn, &prologue, PIR_OP_MEMSET, al,
                                 pir_op_val(retbuf_stg, tptr), pir_op_imm_i(0u, false, ti8),
                                 8u, idx_ty, ln, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, 0u);
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = pir_op_val(retbuf_stg, tptr);
            pa.operands[1]   = pir_op_imm_i(8u - ly.size, false, idx_ty);
            pa.results[0]    = retbuf_local;
            pir_fn_append_inst(fn, &prologue, pa);
        } else {
            PirInst al_i = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, ln, 0u);
            al_i.imm_u64    = sz;
            al_i.align      = al;
            al_i.results[0] = retbuf_local;
            pir_fn_append_inst(fn, &prologue, al_i);
            if (ly.size < sz || agg_has_padding(mod, target, plan->retbuf_agg_ty, true)) {
                pir_lower_emit_memop(mod, fn, &prologue, PIR_OP_MEMSET, al,
                                     pir_op_val(retbuf_local, tptr), pir_op_imm_i(0u, false, ti8),
                                     sz, idx_ty, ln, 0u);
            }
            if (ppc32_rjust_pair) {
                retbuf_stg = pir_fn_new_val(mod, fn, "rb_stg", tptr, 0u, PIR_INVALID_ID, 0u);
                PirInst stg_i = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, ln, 0u);
                stg_i.imm_u64    = 8u;
                stg_i.align      = 4u;
                stg_i.results[0] = retbuf_stg;
                pir_fn_append_inst(fn, &prologue, stg_i);
            }
        }
    }

    /* Unpack DIRECT byval register params into local allocas reusing original param ValueIds. */
    uint32_t new_p_idx = (plan->has_retbuf && !direct_retbuf) ? 1u : 0u;
    uint32_t old_start = plan->has_retbuf ? 1u : 0u;
    for (uint32_t i = old_start; i < old_count; ++i) {
        const PirAbiArgInfo *info = &plan->param_infos[i];
        new_p_idx += info->pad_gp_before + info->pad_fp_before;
        if (old_params[i].abi_kind == PIR_PARAM_BYVAL && info->kind == PIR_ABI_DIRECT) {
            uint64_t reg_bytes = 0u;
            uint32_t max_al    = 1u;
            reg_bundle_info(mod, target, info, &reg_bytes, &max_al);
            PirTypeLayout ly = pir_type_layout(mod, target, old_params[i].abi_type);
            uint64_t sz = reg_bytes > ly.size ? reg_bytes : ly.size;
            if (sz == 0u) sz = 1u;
            uint32_t al = max_al > ly.align ? max_al : ly.align;

            PirValueId loc_v = old_params[i].val_id;
            fn->values.data[loc_v].def_block   = 0u;
            fn->values.data[loc_v].param_index = 0u;
            PirInst al_i = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, ln, 0u);
            al_i.imm_u64 = sz; al_i.align = al; al_i.results[0] = loc_v;
            pir_fn_append_inst(fn, &prologue, al_i);

            bool ppc64_be_rjust = (target->arch == PIR_ARCH_PPC64 && target->is_big_endian &&
                                   info->reg_count == 1u &&
                                   info->regs[0].kind == PIR_TYPE_SCALAR &&
                                   info->regs[0].u.scalar == PIR_SCALAR_I64 &&
                                   ly.size > 0u && ly.size < 8u);
            for (uint32_t k = 0u; k < info->reg_count; ++k) {
                PirTypeLayout rl = pir_type_layout(mod, target, info->regs[k]);
                uint64_t off = abi_reg_offset(mod, target, info, k);
                PirValueId sp = pir_emit_ptr_add_const(mod, fn, 0u, &prologue, loc_v, off, target, ln, 0u);
                PirValueId pv = fn->params[new_p_idx + k].val_id;
                if (ppc64_be_rjust && k == 0u) {
                    /* ELFv2 BE 1..7B struct arrives right-justified in i64; shift left so
                     * bytes sit at [loc_v + 0 .. loc_v + ly.size - 1] in big-endian memory. */
                    uint64_t sh_bits = (8u - ly.size) * 8u;
                    pv = pir_lower_emit_bin(mod, fn, 0u, &prologue, PIR_OP_SHL, info->regs[k], 0u,
                                            pir_op_val(pv, info->regs[k]),
                                            pir_op_imm_i(sh_bits, false, info->regs[k]),
                                            ln, 0u, PIR_INVALID_ID);
                }
                pir_lower_emit_store(mod, fn, &prologue, info->regs[k],
                                     pir_op_val(pv, info->regs[k]),
                                     sp, clamp_field_align(al, off, rl.align), 0u, ln, 0u);
            }
            new_p_idx += info->reg_count;
        } else if (old_params[i].abi_kind == PIR_PARAM_NORMAL && info->kind == PIR_ABI_INDIRECT) {
            PirTypeLayout ly = pir_type_layout(mod, target, old_params[i].type);
            uint32_t ld_al = ly.align;
            if (info->stack_byval_align > 0u && info->stack_byval_align < ld_al) {
                ld_al = info->stack_byval_align;
            }
            PirValueId loc_v = old_params[i].val_id;
            (void)pir_lower_emit_load(mod, fn, 0u, &prologue, old_params[i].type,
                                      fn->params[new_p_idx].val_id, ld_al, 0u, ln, 0u, loc_v);
            new_p_idx++;
        } else {
            new_p_idx++;
        }
    }

    pir_fn_prepend_entry_insts(fn, &prologue);

    /* For direct retbuf or sret-returned-in-reg: lower any tailcall
     * to call + ret so retbuf_local stays live and epilogue return
     * register loading runs before returning. */
    if (plan->has_retbuf && (direct_retbuf || fn->cabi_ret.kind != PIR_CABI_RET_NONE)) {
        PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec *bi = &fn->blocks.data[b].insts;
            if (bi->len == 0u) continue;
            PirInstId tid = bi->data[bi->len - 1u];
            PirInst copy = fn->insts.data[tid];
            if (copy.op != PIR_OP_TAILCALL && copy.op != PIR_OP_TAILCALL_INDIRECT) continue;
            bi->len--; /* pop tailcall */
            PirInst cl = pir_make_inst(copy.op == PIR_OP_TAILCALL_INDIRECT ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL,
                                       tvoid, copy.src_line, copy.loc_idx);
            cl.flags         = copy.flags;
            cl.sig_id        = copy.sig_id;
            cl.operand_count = copy.operand_count;
            cl.operands      = copy.operands;
            pir_fn_append_inst(fn, bi, cl);
            PirInst rt = pir_make_inst(PIR_OP_RET, tvoid, copy.src_line, copy.loc_idx);
            pir_fn_append_inst(fn, bi, rt);
        }
    }

    /* For direct retbuf: load return register(s) from retbuf_local before every `ret`. */
    if (direct_retbuf && plan->ret_info.reg_count >= 1u) {
        uint32_t rc = plan->ret_info.reg_count;
        PirTypeLayout ly = pir_type_layout(mod, target, plan->retbuf_agg_ty);
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec *bi = &fn->blocks.data[b].insts;
            if (bi->len == 0u) continue;
            PirInstId tid = bi->data[bi->len - 1u];
            if (fn->insts.data[tid].op != PIR_OP_RET) continue;
            uint32_t rln = fn->insts.data[tid].src_line;
            uint32_t rlc = fn->insts.data[tid].loc_idx;
            bi->len--; /* pop ret */

            PirOperand ret_ops[PIR_ABI_MAX_REGS];
            if (ppc32_rjust_pair) {
                if (!ppc32_inline_stg) {
                    pir_lower_emit_memop(mod, fn, bi, PIR_OP_MEMSET, 4u,
                                         pir_op_val(retbuf_stg, tptr), pir_op_imm_i(0u, false, ti8),
                                         8u, idx_ty, rln, rlc);
                    PirValueId dp = pir_emit_ptr_add_const(mod, fn, b, bi, retbuf_stg,
                                                           8u - ly.size, target, rln, rlc);
                    pir_lower_emit_memop(mod, fn, bi, PIR_OP_MEMCPY, 1u,
                                         pir_op_val(dp, tptr), pir_op_val(retbuf_local, tptr),
                                         ly.size, idx_ty, rln, rlc);
                }
                PirType r0_ty = plan->ret_info.regs[0];
                PirType r1_ty = plan->ret_info.regs[1];
                PirValueId v0 = pir_lower_emit_load(mod, fn, b, bi, r0_ty, retbuf_stg, 4u, 0u,
                                                    rln, rlc, PIR_INVALID_ID);
                PirValueId p4 = pir_emit_ptr_add_const(mod, fn, b, bi, retbuf_stg, 4u, target, rln, rlc);
                PirValueId v1 = pir_lower_emit_load(mod, fn, b, bi, r1_ty, p4, 4u, 0u,
                                                    rln, rlc, PIR_INVALID_ID);
                ret_ops[0] = pir_op_val(v0, r0_ty);
                ret_ops[1] = pir_op_val(v1, r1_ty);
            } else {
                for (uint32_t k = 0u; k < rc; ++k) {
                    PirType rty = plan->ret_info.regs[k];
                    uint64_t roff = abi_reg_offset(mod, target, &plan->ret_info, k);
                    PirTypeLayout rl = pir_type_layout(mod, target, rty);
                    PirValueId lp = pir_emit_ptr_add_const(mod, fn, b, bi, retbuf_local, roff, target, rln, rlc);
                    PirValueId rv = pir_lower_emit_load(mod, fn, b, bi, rty, lp,
                                                        clamp_field_align(retbuf_al, roff, rl.align), 0u,
                                                        rln, rlc, PIR_INVALID_ID);
                    if (rc == 1u && target->is_big_endian &&
                        target->arch != PIR_ARCH_SPARC64 &&
                        target->arch != PIR_ARCH_MIPS64 &&
                        roff == 0u && ly.size > 0u && ly.size < rl.size &&
                        rty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(rty.u.scalar)) {
                        /* Right-justify big-endian small struct (e.g., 3B in i32 -> shift right 8 bits). */
                        uint64_t sh_bits = (rl.size - ly.size) * 8u;
                        rv = pir_lower_emit_bin(mod, fn, b, bi, PIR_OP_SHR, rty, 0u,
                                                pir_op_val(rv, rty), pir_op_imm_i(sh_bits, false, rty),
                                                rln, rlc, PIR_INVALID_ID);
                    }
                    ret_ops[k] = pir_op_val(rv, rty);
                }
            }

            PirInst ret_i = pir_make_inst(PIR_OP_RET, plan->ret_info.regs[0], rln, rlc);
            ret_i.operand_count = rc;
            ret_i.operands      = pir_alloc_ops(mod, rc);
            memcpy(ret_i.operands, ret_ops, rc * sizeof(PirOperand));
            pir_fn_append_inst(fn, bi, ret_i);
        }
    }
}

static bool cabi_plan_writes_retbuf(const CabiPlan *p) {
    return p->has_retbuf && p->ret_info.kind == PIR_ABI_INDIRECT;
}

static void strip_unneeded_ext_attrs(const PirTargetSpec *target, PirCallingConv cc,
                                     PirParamDecl *params, uint32_t param_count,
                                     PirType ret_type, uint32_t *attrs) {
    if (cc != PIR_CC_C) return;
    for (uint32_t p = 0u; p < param_count; ++p) {
        if ((params[p].attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u) {
            if (params[p].type.kind != PIR_TYPE_SCALAR ||
                !pir_abi_keeps_ext_attr(target, params[p].type.u.scalar)) {
                params[p].attrs &= ~(uint32_t)(PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT);
            }
        }
    }
    if (attrs && (*attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
        if (ret_type.kind != PIR_TYPE_SCALAR ||
            !pir_abi_keeps_ext_attr(target, ret_type.u.scalar)) {
            *attrs &= ~(uint32_t)(PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT);
        }
    }
}

static bool call_has_va_special(const PirTargetSpec *target, const PirInst *inst, uint32_t fixed_params) {
    for (uint32_t k = fixed_params + 1u; k < inst->operand_count; ++k) {
        const PirOperand *op = &inst->operands[k];
        if (op->call_abi == PIR_PARAM_BYVAL ||
            op->call_attrs != 0u ||
            (op->type.kind == PIR_TYPE_SCALAR &&
             (op->type.u.scalar == PIR_SCALAR_I8 ||
              (op->type.u.scalar == PIR_SCALAR_I16 && target->ptr_bytes >= 4u) ||
              op->type.u.scalar == PIR_SCALAR_I64 ||
              op->type.u.scalar == PIR_SCALAR_I128 ||
              op->type.u.scalar == PIR_SCALAR_F32 ||
              op->type.u.scalar == PIR_SCALAR_F64)) ||
            op->type.kind == PIR_TYPE_VECTOR) {
            return true;
        }
    }
    return false;
}

bool pir_lower_cabi(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    /* 1. Compute ABI plans for all functions & signatures before mutating anything. */
    CabiPlan *fn_plans  = (CabiPlan *)calloc(mod->funcs.len + 1u, sizeof(CabiPlan));
    CabiPlan *sig_plans = (CabiPlan *)calloc(mod->sigs.len + 1u, sizeof(CabiPlan));
    if (!fn_plans || !sig_plans) abort();

    bool ok = true;
    for (uint32_t i = 0u; i < mod->funcs.len && ok; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        ok = build_plan(mod, target, f->cc, f->params, f->param_count, f->ret_type, f->ret_count,
                        f->is_variadic, f->cabi_ret.kind, diag, f->src_line, &fn_plans[i]);
    }
    for (uint32_t i = 0u; i < mod->sigs.len && ok; ++i) {
        const PirSigDef *s = &mod->sigs.data[i];
        ok = build_plan(mod, target, s->cc, s->params, s->param_count, s->ret_type, s->ret_count,
                        s->is_variadic, s->cabi_ret.kind, diag, s->src_line, &sig_plans[i]);
    }
    if (!ok) goto cleanup;

    /* 2. Rewrite all call / call_indirect sites. */
    for (uint32_t fi = 0u; fi < mod->funcs.len && ok; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;
        PirInstIdVec entry_allocas = {0};
        for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
            PirInstIdVec out = {0};
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                const CabiPlan     *plan    = NULL;
                const PirParamDecl *cparams = NULL;
                uint32_t            cpcount = 0u;
                bool                cva     = false;
                if ((copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT) &&
                    copy.sig_id < mod->sigs.len) {
                    const PirSigDef *sig = &mod->sigs.data[copy.sig_id];
                    plan = &sig_plans[copy.sig_id];
                    cparams = sig->params; cpcount = sig->param_count; cva = sig->is_variadic;
                } else if (copy.op == PIR_OP_CALL && copy.operands[0].kind == PIR_OPER_SYM &&
                           copy.operands[0].u.sym.is_func) {
                    PirFuncId cid = copy.operands[0].u.sym.id;
                    const PirFunction *cal = &mod->funcs.data[cid];
                    plan = &fn_plans[cid];
                    cparams = cal->params; cpcount = cal->param_count; cva = cal->is_variadic;
                }
                if (plan && (plan->needs_rewrite || (cva && call_has_va_special(target, &copy, cpcount)))) {
                    if (!rewrite_call_site(mod, target, fn, b, &out, &entry_allocas, &copy,
                                           plan, cparams, cva, diag)) {
                        ok = false;
                        break;
                    }
                    continue;
                }
                PIR_VEC_PUSH(&out, iid);
            }
            if (!ok) {
                PIR_VEC_FREE(&out);
                break;
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
        if (ok) {
            pir_fn_prepend_entry_insts(fn, &entry_allocas);
        } else {
            PIR_VEC_FREE(&entry_allocas);
        }
    }
    if (!ok) goto cleanup;

    /* 3. Rewrite all function definitions & extern declarations. */
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        PirFunction *fn = &mod->funcs.data[i];
        if (fn_plans[i].needs_rewrite) {
            if (cabi_plan_writes_retbuf(&fn_plans[i])) {
                fn->attrs &= ~(uint32_t)PIR_FATTR_READONLY;
            }
            if (fn->is_defined && fn->naked_asm == NULL) {
                rewrite_defined_callee(mod, target, fn, &fn_plans[i]);
            } else {
                rewrite_param_decls(mod, target, &fn_plans[i], &fn->params, &fn->param_count,
                                    &fn->ret_type, &fn->ret_types, &fn->ret_count, &fn->cabi_ret, NULL);
            }
        }
        strip_unneeded_ext_attrs(target, fn->cc, fn->params, fn->param_count, fn->ret_type, &fn->attrs);
    }

    /* 4. Rewrite all signature declarations. */
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        PirSigDef *s = &mod->sigs.data[i];
        if (sig_plans[i].needs_rewrite) {
            if (cabi_plan_writes_retbuf(&sig_plans[i])) {
                s->attrs &= ~(uint32_t)PIR_FATTR_READONLY;
            }
            rewrite_param_decls(mod, target, &sig_plans[i], &s->params, &s->param_count,
                                &s->ret_type, &s->ret_types, &s->ret_count, &s->cabi_ret, NULL);
        }
        strip_unneeded_ext_attrs(target, s->cc, s->params, s->param_count, s->ret_type, &s->attrs);
    }

cleanup:
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) free(fn_plans[i].param_infos);
    for (uint32_t i = 0u; i < mod->sigs.len; ++i)  free(sig_plans[i].param_infos);
    free(fn_plans);
    free(sig_plans);
    return ok;
}
