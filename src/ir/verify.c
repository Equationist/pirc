/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "ir/verify.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "common/symset.h"
#include "lower/lower.h"
#include "target/target.h"

typedef struct {
    uint64_t hi;
    uint64_t lo;
} SwitchU128;

typedef struct {
    SwitchU128 lo;
    SwitchU128 hi;
} SwitchU128Interval;

static int cmp_u128(SwitchU128 a, SwitchU128 b) {
    if (a.hi < b.hi) return -1;
    if (a.hi > b.hi) return 1;
    if (a.lo < b.lo) return -1;
    if (a.lo > b.lo) return 1;
    return 0;
}

static int cmp_switch_u128_interval(const void *a, const void *b) {
    const SwitchU128Interval *x = (const SwitchU128Interval *)a;
    const SwitchU128Interval *y = (const SwitchU128Interval *)b;
    int c = cmp_u128(x->lo, y->lo);
    if (c != 0) return c;
    return cmp_u128(x->hi, y->hi);
}

static SwitchU128 switch_max_u128(uint32_t sw_bits) {
    SwitchU128 r;
    if (sw_bits >= 128u) {
        r.hi = UINT64_MAX;
        r.lo = UINT64_MAX;
    } else if (sw_bits == 64u) {
        r.hi = 0u;
        r.lo = UINT64_MAX;
    } else {
        r.hi = 0u;
        r.lo = (sw_bits > 0u) ? ((UINT64_C(1) << sw_bits) - 1u) : 0u;
    }
    return r;
}

static bool check_switch_signed_bound(uint32_t sw_bits, uint64_t hi, uint64_t lo, bool is_neg) {
    if (sw_bits < 64u) {
        if (hi != 0u) return false;
        uint64_t min_mag = UINT64_C(1) << (sw_bits - 1u);
        return is_neg ? (lo <= min_mag) : (lo <= min_mag - 1u);
    }
    if (sw_bits == 64u) {
        if (hi != 0u) return false;
        uint64_t min_mag = UINT64_C(1) << 63;
        return is_neg ? (lo <= min_mag) : (lo <= min_mag - 1u);
    }
    if (sw_bits == 128u) {
        uint64_t sign_bit = UINT64_C(1) << 63;
        if (is_neg) {
            return (hi < sign_bit) || (hi == sign_bit && lo == 0u);
        }
        return hi < sign_bit;
    }
    return false;
}

static bool check_switch_unsigned_bound(uint32_t sw_bits, uint64_t hi, uint64_t lo, bool is_neg) {
    if (is_neg) return false;
    if (sw_bits < 64u) {
        return hi == 0u && lo <= ((UINT64_C(1) << sw_bits) - 1u);
    }
    if (sw_bits == 64u) {
        return hi == 0u;
    }
    return sw_bits == 128u;
}

static bool check_switch_case_bound(uint32_t sw_bits, uint64_t hi, uint64_t lo, bool is_neg) {
    if (is_neg) {
        return check_switch_signed_bound(sw_bits, hi, lo, true);
    }
    return check_switch_unsigned_bound(sw_bits, hi, lo, false);
}

static int cmp_switch_signed_128(uint64_t a_hi, uint64_t a_lo, bool a_neg,
                                 uint64_t b_hi, uint64_t b_lo, bool b_neg) {
    bool an = a_neg && (a_hi != 0u || a_lo != 0u);
    bool bn = b_neg && (b_hi != 0u || b_lo != 0u);
    if (an && !bn) return -1;
    if (!an && bn) return 1;
    SwitchU128 a = { a_hi, a_lo };
    SwitchU128 b = { b_hi, b_lo };
    return an ? cmp_u128(b, a) : cmp_u128(a, b);
}

static SwitchU128 switch_to_u128(uint64_t hi, uint64_t lo, bool is_neg, uint32_t sw_bits) {
    if (is_neg) {
        uint64_t nlo = ~lo + 1u;
        uint64_t cy  = (nlo == 0u) ? 1u : 0u;
        lo = nlo;
        hi = ~hi + cy;
    }
    SwitchU128 mask = switch_max_u128(sw_bits);
    SwitchU128 r;
    r.hi = hi & mask.hi;
    r.lo = lo & mask.lo;
    return r;
}

typedef struct {
    const PirModule     *mod;
    PirVerifyMode        mode;
    const PirTargetSpec *target;
    PirDiag             *diag;
    PirSymSet            ref_syms;
    PirSymSet            tls_syms;
    PirSymSet            func_syms;
    PirSymMap            glob_idx;
    PirSymSet            elf_secs;
    PirSymSet            macho_zf_secs;
} Verifier;

static const char *type_str(const PirModule *mod, PirType ty, char *buf, size_t n) {
    switch (ty.kind) {
        case PIR_TYPE_SCALAR:
            switch (ty.u.scalar) {
                case PIR_SCALAR_VOID:   return "void";
                case PIR_SCALAR_I8:     return "i8";
                case PIR_SCALAR_I16:    return "i16";
                case PIR_SCALAR_I32:    return "i32";
                case PIR_SCALAR_I64:    return "i64";
                case PIR_SCALAR_I128:   return "i128";
                case PIR_SCALAR_IPTR:   return "iptr";
                case PIR_SCALAR_F16:    return "f16";
                case PIR_SCALAR_F32:    return "f32";
                case PIR_SCALAR_F64:    return "f64";
                case PIR_SCALAR_PTR:
                    if (ty.addrspace != 0u) {
                        snprintf(buf, n, "ptr(%u)", (unsigned)ty.addrspace);
                        return buf;
                    }
                    return "ptr";
                case PIR_SCALAR_VALIST: return "va_list";
            }
            return "void";
        case PIR_TYPE_VECTOR:
            switch (ty.u.vec) {
                case PIR_VEC_NONE:   return "none";
                case PIR_VEC_V8I8:   return "v8i8";
                case PIR_VEC_V4I16:  return "v4i16";
                case PIR_VEC_V2I32:  return "v2i32";
                case PIR_VEC_V2F32:  return "v2f32";
                case PIR_VEC_V16I8:  return "v16i8";
                case PIR_VEC_V8I16:  return "v8i16";
                case PIR_VEC_V4I32:  return "v4i32";
                case PIR_VEC_V2I64:  return "v2i64";
                case PIR_VEC_V4F32:  return "v4f32";
                case PIR_VEC_V2F64:  return "v2f64";
                case PIR_VEC_V32I8:  return "v32i8";
                case PIR_VEC_V16I16: return "v16i16";
                case PIR_VEC_V8I32:  return "v8i32";
                case PIR_VEC_V4I64:  return "v4i64";
                case PIR_VEC_V8F32:  return "v8f32";
                case PIR_VEC_V4F64:  return "v4f64";
                case PIR_VEC_V64I8:  return "v64i8";
                case PIR_VEC_V32I16: return "v32i16";
                case PIR_VEC_V16I32: return "v16i32";
                case PIR_VEC_V8I64:  return "v8i64";
                case PIR_VEC_V16F32: return "v16f32";
                case PIR_VEC_V8F64:  return "v8f64";
            }
            return "none";
        case PIR_TYPE_NAMED_AGG:
            if (ty.u.agg_id < mod->agg_types.len) {
                if (mod->agg_types.data[ty.u.agg_id].name) {
                    snprintf(buf, n, "@%s", mod->agg_types.data[ty.u.agg_id].name);
                } else {
                    snprintf(buf, n, "array(%" PRIu64 ", ...)",
                             mod->agg_types.data[ty.u.agg_id].array_len);
                }
            } else {
                snprintf(buf, n, "array(...)");
            }
            return buf;
    }
    return "?";
}

static bool has_symbol(const Verifier *v, const char *name) {
    return pir_symset_contains(&v->ref_syms, name);
}

static bool check_lir_type(Verifier *v, PirType ty, uint32_t line, const char *ctx) {
    if (v->mode != PIR_VERIFY_LIR) return true;
    switch (ty.kind) {
        case PIR_TYPE_SCALAR:
            if (ty.u.scalar == PIR_SCALAR_I128) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids 'i128' in %s", ctx);
                return false;
            }
            if (ty.u.scalar == PIR_SCALAR_IPTR) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids 'iptr' in %s", ctx);
                return false;
            }
            if (ty.u.scalar == PIR_SCALAR_F16) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids 'f16' in %s", ctx);
                return false;
            }
            if (ty.u.scalar == PIR_SCALAR_I64 && v->target &&
                v->target->caps.max_int_bits > 0u && v->target->caps.max_int_bits < 64u) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids 'i64' on %u-bit target in %s",
                               (unsigned)v->target->caps.max_int_bits, ctx);
                return false;
            }
            if (ty.u.scalar == PIR_SCALAR_I32 && v->target &&
                v->target->caps.max_int_bits > 0u && v->target->caps.max_int_bits < 32u) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids 'i32' on %u-bit target in %s",
                               (unsigned)v->target->caps.max_int_bits, ctx);
                return false;
            }
            if ((ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64) &&
                v->target && !v->target->caps.has_hw_fp) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids float scalar on soft-float target in %s", ctx);
                return false;
            }
            if (ty.u.scalar == PIR_SCALAR_VALIST) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids 'va_list' in %s", ctx);
                return false;
            }
            return true;
        case PIR_TYPE_VECTOR:
            if (ty.u.vec == PIR_VEC_NONE) {
                pir_diag_error(v->diag, line, 0u, "invalid vector type 'none' in %s", ctx);
                return false;
            }
            if (v->target && !v->target->caps.has_hw_fp &&
                pir_scalar_is_float(pir_vec_elem_scalar(ty.u.vec))) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids float vector on soft-float target in %s", ctx);
                return false;
            }
            if (v->target && pir_vec_bits(ty.u.vec) > v->target->caps.max_simd_bits) {
                pir_diag_error(v->diag, line, 0u,
                               "LIR vector width %u exceeds target max_simd_bits %u in %s",
                               (unsigned)pir_vec_bits(ty.u.vec),
                               (unsigned)v->target->caps.max_simd_bits, ctx);
                return false;
            }
            return true;
        case PIR_TYPE_NAMED_AGG:
            pir_diag_error(v->diag, line, 0u, "LIR forbids aggregate type in %s", ctx);
            return false;
    }
    return true;
}

static bool check_ssa_type(Verifier *v, PirType ty, uint32_t line, const char *ctx) {
    if (!pir_type_is_ssa(ty)) {
        char b[64];
        pir_diag_error(v->diag, line, 0u, "type '%s' is not valid in SSA (%s)",
                       type_str(v->mod, ty, b, sizeof(b)), ctx);
        return false;
    }
    return check_lir_type(v, ty, line, ctx);
}

static bool check_agg_cycles(Verifier *v, uint32_t start_id, uint8_t *color) {
    if (color[start_id] == 2u) return true;
    typedef struct { uint32_t id; uint32_t next_field; } Frame;
    PIR_VEC(Frame) stk = {0};
    Frame init = { start_id, 0u };
    PIR_VEC_PUSH(&stk, init);
    color[start_id] = 1u;

    bool ok = true;
    while (stk.len > 0u) {
        Frame *top = &stk.data[stk.len - 1u];
        const PirAggDef *a = &v->mod->agg_types.data[top->id];
        uint32_t child = PIR_INVALID_ID;
        if (a->kind == PIR_AGG_ARRAY) {
            if (top->next_field == 0u) {
                top->next_field = 1u;
                if (a->elem_type.kind == PIR_TYPE_NAMED_AGG &&
                    a->elem_type.u.agg_id < v->mod->agg_types.len) {
                    child = a->elem_type.u.agg_id;
                }
            }
        } else {
            while (top->next_field < a->field_count) {
                PirType ft = a->fields[top->next_field++];
                if (ft.kind == PIR_TYPE_NAMED_AGG && ft.u.agg_id < v->mod->agg_types.len) {
                    child = ft.u.agg_id;
                    break;
                }
            }
        }
        if (child != PIR_INVALID_ID) {
            if (color[child] == 1u) {
                pir_diag_error(v->diag, v->mod->agg_types.data[child].src_line, 0u,
                               "recursive/cyclic aggregate type '@%s'",
                               v->mod->agg_types.data[child].name
                                   ? v->mod->agg_types.data[child].name : "anon");
                ok = false;
                break;
            }
            if (color[child] == 0u) {
                color[child] = 1u;
                Frame nf = { child, 0u };
                PIR_VEC_PUSH(&stk, nf);
            }
        } else {
            color[top->id] = 2u;
            stk.len--;
        }
    }
    PIR_VEC_FREE(&stk);
    return ok;
}

static bool is_ptr_type(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_PTR;
}

static bool is_valid_vec_type(PirType t) {
    return t.kind == PIR_TYPE_VECTOR && t.u.vec != PIR_VEC_NONE;
}

static bool align_valid_u32(uint32_t al) {
    return pir_is_pow2_u32(al) && al <= (1u << 28);
}

static uint64_t max_obj_bytes(const PirTargetSpec *target) {
    return pir_max_alloc_bytes(target ? target->ptr_bytes : 8u);
}

static void verify_lowered_cabi_meta(Verifier *v, uint32_t line, const char *ctx_prefix,
                                     const char *name, bool is_valid_byval_ptr,
                                     uint64_t byval_size, uint32_t byval_align,
                                     uint32_t stack_align, uint64_t max_sz) {
    if (byval_size > 0u) {
        if (v->target && !v->target->abi_supports_byval_size) {
            pir_diag_error(v->diag, line, 0u,
                           "%s'%s': byval_size is not valid on target '%s'",
                           ctx_prefix, name, v->target->triple ? v->target->triple : "?");
        }
        if (!is_valid_byval_ptr) {
            pir_diag_error(v->diag, line, 0u,
                           "%s'%s': byval_size requires normal ptr value or symbol",
                           ctx_prefix, name);
        } else if (byval_size > max_sz || byval_size > (UINT64_C(16) * 1024u * 1024u)) {
            pir_diag_error(v->diag, line, 0u,
                           "%s'%s': byval_size %" PRIu64 " exceeds maximum",
                           ctx_prefix, name, byval_size);
        }
    }
    if (byval_align != 0u) {
        if (byval_size == 0u || !align_valid_u32(byval_align)) {
            pir_diag_error(v->diag, line, 0u,
                           "%s'%s': invalid byval_align %u", ctx_prefix, name, byval_align);
        }
    }
    if (stack_align != 0u && !align_valid_u32(stack_align)) {
        pir_diag_error(v->diag, line, 0u,
                       "%s'%s': invalid stack_align %u", ctx_prefix, name, stack_align);
    }
}

static void verify_params_and_ret(Verifier *v, const char *owner, uint32_t line,
                                  PirCallingConv cc, uint32_t fn_attrs,
                                  const PirParamDecl *params,
                                  uint32_t param_count, bool is_variadic,
                                  PirType ret_type, const PirType *ret_types, uint32_t ret_count,
                                  const PirCabiRetInfo *cabi_ret) {
    uint64_t max_sz = max_obj_bytes(v->target);
    if (is_variadic && cc != PIR_CC_C) {
        pir_diag_error(v->diag, line, 0u, "'%s': variadic '...' requires cc \"c\"", owner);
    }
    uint32_t rc = pir_ret_list_count(ret_type, ret_count);
    if (rc >= 2u) {
        if (v->mode == PIR_VERIFY_HIR && cc != PIR_CC_INTERNAL) {
            pir_diag_error(v->diag, line, 0u,
                           "'%s': multi-value return requires cc \"internal\"", owner);
        }
        uint32_t gp_cnt = 0u, fp_cnt = 0u;
        for (uint32_t r = 0u; r < rc; ++r) {
            PirType rt = pir_ret_list_type(ret_type, ret_types, ret_count, r);
            if (pir_type_is_void(rt)) {
                pir_diag_error(v->diag, line, 0u, "'%s': void not allowed inside multi-value return", owner);
            } else {
                check_ssa_type(v, rt, line, "return type");
            }
            if (rt.kind == PIR_TYPE_VECTOR || pir_type_is_float(rt)) fp_cnt++;
            else gp_cnt++;
        }
        if (v->mode == PIR_VERIFY_LIR && v->target) {
            if (cc == PIR_CC_C) {
                uint32_t max_mr = (uint32_t)v->target->abi_max_multi_ret_regs;
                if (max_mr <= 1u) {
                    pir_diag_error(v->diag, line, 0u,
                                   "'%s': target does not support multi-value cc \"c\" returns", owner);
                } else if (rc > max_mr) {
                    pir_diag_error(v->diag, line, 0u,
                                   "'%s': LIR cc \"c\" multi-value return exceeds target abi_max_multi_ret_regs (%u)",
                                   owner, max_mr);
                }
            } else {
                uint32_t max_rr = v->target->caps.max_ret_regs > 0u ? (uint32_t)v->target->caps.max_ret_regs : 1u;
                if (rc > max_rr || gp_cnt > max_rr || fp_cnt > max_rr) {
                    pir_diag_error(v->diag, line, 0u,
                                   "'%s': LIR multi-value return exceeds target max_ret_regs (%u)", owner, max_rr);
                }
            }
        }
    } else if (rc == 1u) {
        check_ssa_type(v, ret_type, line, "return type");
    }
    if ((fn_attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
        if (rc != 1u || ret_type.kind != PIR_TYPE_SCALAR ||
            (ret_type.u.scalar != PIR_SCALAR_I8 && ret_type.u.scalar != PIR_SCALAR_I16 &&
             ret_type.u.scalar != PIR_SCALAR_I32)) {
            pir_diag_error(v->diag, line, 0u, "'%s': signext/zeroext return only valid on single i8/i16/i32", owner);
        }
        if ((fn_attrs & PIR_FATTR_RET_SIGNEXT) != 0u && (fn_attrs & PIR_FATTR_RET_ZEROEXT) != 0u) {
            pir_diag_error(v->diag, line, 0u, "'%s': return cannot have both signext and zeroext", owner);
        }
    }
    bool has_hir_abi = false;
    bool has_lowered_abi = (cabi_ret && cabi_ret->kind != PIR_CABI_RET_NONE) ||
                           (cc == PIR_CC_C && rc >= 2u);
    for (uint32_t i = 0u; i < param_count; ++i) {
        const PirParamDecl *pd = &params[i];
        if (pd->name && pd->name[0] != '\0') {
            for (uint32_t j = 0u; j < i; ++j) {
                if (params[j].name && strcmp(params[j].name, pd->name) == 0) {
                    pir_diag_error(v->diag, line, 0u, "'%s': duplicate parameter name '%%%s'",
                                   owner, pd->name);
                    break;
                }
            }
        }
        if (pd->abi_kind != PIR_PARAM_NORMAL) {
            has_hir_abi = true;
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, line, 0u, "LIR forbids byval/retbuf parameter on '%s'", owner);
            }
            if (cc != PIR_CC_C) {
                pir_diag_error(v->diag, line, 0u, "'%s': byval/retbuf requires cc \"c\"", owner);
            }
            if (pd->abi_kind == PIR_PARAM_RETBUF) {
                if (i != 0u) {
                    pir_diag_error(v->diag, line, 0u, "'%s': retbuf must be parameter 0", owner);
                }
                if (!(ret_type.kind == PIR_TYPE_SCALAR && ret_type.u.scalar == PIR_SCALAR_VOID)) {
                    pir_diag_error(v->diag, line, 0u, "'%s': retbuf function must return void", owner);
                }
                if (pd->abi_type.kind != PIR_TYPE_NAMED_AGG ||
                    pd->abi_type.u.agg_id >= v->mod->agg_types.len) {
                    pir_diag_error(v->diag, line, 0u, "'%s': retbuf requires aggregate type", owner);
                }
            } else { /* BYVAL */
                bool ok = (pd->abi_type.kind == PIR_TYPE_NAMED_AGG &&
                           pd->abi_type.u.agg_id < v->mod->agg_types.len) ||
                          (pd->abi_type.kind == PIR_TYPE_SCALAR &&
                           pd->abi_type.u.scalar == PIR_SCALAR_VALIST);
                if (!ok) {
                    pir_diag_error(v->diag, line, 0u, "'%s': byval requires aggregate or va_list", owner);
                }
            }
        } else {
            check_ssa_type(v, pd->type, line, "parameter");
        }
        if (pd->abi_byval_size > 0u || pd->abi_byval_align != 0u ||
            pd->abi_stack_align != 0u || pd->abi_force_stack ||
            pd->abi_group_words != 0u) {
            has_lowered_abi = true;
            if (cc != PIR_CC_C) {
                pir_diag_error(v->diag, line, 0u, "'%s': lowered C ABI parameter metadata requires cc \"c\"", owner);
            }
        }
        verify_lowered_cabi_meta(v, line, "", owner,
                                 pd->abi_kind == PIR_PARAM_NORMAL && is_ptr_type(pd->type),
                                 pd->abi_byval_size, pd->abi_byval_align, pd->abi_stack_align,
                                 max_sz);
        if (pd->abi_kind != PIR_PARAM_NORMAL &&
            (pd->abi_stack_align != 0u || pd->abi_force_stack || pd->abi_group_words != 0u)) {
            pir_diag_error(v->diag, line, 0u, "'%s': stack_align/force_stack/group_words cannot be combined with HIR byval/retbuf", owner);
        }
        if ((pd->attrs & PIR_PATTR_NOALIAS) != 0u &&
            !(pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_PTR)) {
            pir_diag_error(v->diag, line, 0u, "'%s': noalias only valid on ptr parameter", owner);
        }
        if ((pd->attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u) {
            if (pd->type.kind != PIR_TYPE_SCALAR ||
                (pd->type.u.scalar != PIR_SCALAR_I8 && pd->type.u.scalar != PIR_SCALAR_I16 &&
                 pd->type.u.scalar != PIR_SCALAR_I32)) {
                pir_diag_error(v->diag, line, 0u, "'%s': signext/zeroext only valid on i8/i16/i32 parameter", owner);
            }
            if ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u && (pd->attrs & PIR_PATTR_ZEROEXT) != 0u) {
                pir_diag_error(v->diag, line, 0u, "'%s': parameter cannot have both signext and zeroext", owner);
            }
        }
    }
    if (has_hir_abi && has_lowered_abi) {
        pir_diag_error(v->diag, line, 0u,
                       "'%s': cannot mix HIR byval/retbuf with lowered C ABI metadata", owner);
    }
    if (cabi_ret && cabi_ret->kind != PIR_CABI_RET_NONE) {
        if (cc != PIR_CC_C) {
            pir_diag_error(v->diag, line, 0u, "'%s': sret requires cc \"c\"", owner);
        }
        if (v->target) {
            if (cabi_ret->kind == PIR_CABI_RET_SRET_X8 && !v->target->abi_supports_sret_x8) {
                pir_diag_error(v->diag, line, 0u, "'%s': sret_x8 is not valid on this target", owner);
            }
            if (cabi_ret->kind == PIR_CABI_RET_SRET_RAX && !v->target->abi_supports_sret_rax) {
                pir_diag_error(v->diag, line, 0u, "'%s': sret_rax is not valid on this target", owner);
            }
        }
        if (rc != 0u) {
            pir_diag_error(v->diag, line, 0u, "'%s': sret requires void return type", owner);
        }
        if (param_count == 0u || params[0].abi_kind != PIR_PARAM_NORMAL || !is_ptr_type(params[0].type)) {
            pir_diag_error(v->diag, line, 0u, "'%s': sret requires normal ptr parameter 0", owner);
        } else if (params[0].abi_byval_size != 0u || params[0].abi_stack_align != 0u ||
                   params[0].abi_force_stack || params[0].abi_group_words != 0u) {
            pir_diag_error(v->diag, line, 0u, "'%s': sret parameter 0 cannot have byval_size/stack_align/force_stack/group_words", owner);
        }
    }
}

static bool is_atomic_type(PirType t) {
    if (t.kind != PIR_TYPE_SCALAR) return false;
    switch (t.u.scalar) {
        case PIR_SCALAR_I8:
        case PIR_SCALAR_I16:
        case PIR_SCALAR_I32:
        case PIR_SCALAR_I64:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
            return true;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_F16:  case PIR_SCALAR_F32:  case PIR_SCALAR_F64:
        case PIR_SCALAR_VALIST:
            return false;
    }
    return false;
}

static bool is_i8_type(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_I8;
}

static bool is_i32_or_i64(PirType t) {
    return t.kind == PIR_TYPE_SCALAR &&
           (t.u.scalar == PIR_SCALAR_I32 || t.u.scalar == PIR_SCALAR_I64);
}

static bool is_idx_int(const PirTargetSpec *target, PirType t) {
    if (is_i32_or_i64(t)) return true;
    if (t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_IPTR) return true;
    return target && (target->ptr_bytes == 2u || target->caps.max_int_bits == 16u) &&
           t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_I16;
}

static PirType sym_ptr_type(const Verifier *v, const PirOperand *op) {
    if (!op || op->kind != PIR_OPER_SYM || !op->u.sym.name) {
        return pir_type_scalar(PIR_SCALAR_PTR);
    }
    if (!op->u.sym.is_func && op->u.sym.id < v->mod->globals.len) {
        return pir_type_ptr_as(v->mod->globals.data[op->u.sym.id].addrspace);
    }
    uint32_t gid = 0u;
    if (pir_symmap_get(&v->glob_idx, op->u.sym.name, &gid) && gid < v->mod->globals.len) {
        return pir_type_ptr_as(v->mod->globals.data[gid].addrspace);
    }
    return pir_type_scalar(PIR_SCALAR_PTR);
}

static PirType ptr_op_expect(const Verifier *v, const PirFunction *fn, const PirOperand *op) {
    if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len &&
        is_ptr_type(fn->values.data[op->u.val].type)) {
        return fn->values.data[op->u.val].type;
    }
    if (op->kind == PIR_OPER_SYM) {
        return sym_ptr_type(v, op);
    }
    return is_ptr_type(op->type) ? op->type : pir_type_scalar(PIR_SCALAR_PTR);
}

static void check_ptr_result_addrspace(Verifier *v, const PirFunction *fn,
                                       const PirInst *inst, PirType base_ty,
                                       const char *opname) {
    if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= fn->values.len) return;
    PirType rty = fn->values.data[inst->results[0]].type;
    if (!is_ptr_type(rty) || rty.addrspace != base_ty.addrspace) {
        char b1[64], b2[64];
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "%s result type must preserve base pointer address space (expected %s, got %s)",
                       opname,
                       type_str(v->mod, base_ty, b1, sizeof(b1)),
                       type_str(v->mod, rty, b2, sizeof(b2)));
    }
}

static uint32_t popcount_u32(uint32_t x) {
    uint32_t c = 0u;
    while (x) { c += (x & 1u); x >>= 1u; }
    return c;
}

static void check_flags(Verifier *v, const PirInst *inst) {
    uint32_t f = inst->flags;
    if (f == PIR_FLAG_NONE) return;
    uint32_t allowed = PIR_FLAG_NONE;
    switch (inst->op) {
        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
            allowed = PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U |
                      PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U;
            if ((f & ~allowed) != 0u) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "invalid semantic flag for integer add/sub/mul");
                return;
            }
            /* Allowed combinations: single flag, or [unsafe_s, unsafe_u]. */
            if (popcount_u32(f) > 1u && f != (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "conflicting semantic flags on add/sub/mul");
            }
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_trap_arith &&
                (f & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "LIR target does not support trapping add/sub/mul flags");
            }
            return;
        case PIR_OP_DIV_S: case PIR_OP_REM_S:
            allowed = PIR_FLAG_WRAP | PIR_FLAG_UNSAFE;
            break;
        case PIR_OP_DIV_U: case PIR_OP_REM_U:
            allowed = PIR_FLAG_UNSAFE;
            break;
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
            allowed = PIR_FLAG_TRAP | PIR_FLAG_UNSAFE;
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_trap_arith &&
                (f & PIR_FLAG_TRAP) != 0u) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "LIR target does not support [trap] on shifts");
            }
            break;
        case PIR_OP_CLZ: case PIR_OP_CTZ:
            allowed = PIR_FLAG_NONZERO;
            break;
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV:
        case PIR_OP_FSQRT: case PIR_OP_FMA:
            allowed = PIR_FLAG_FAST;
            break;
        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
            allowed = PIR_FLAG_TRAP | PIR_FLAG_UNSAFE;
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_trap_arith &&
                (f & PIR_FLAG_TRAP) != 0u) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "LIR target does not support [trap] on fptosi/fptoui");
            }
            break;
        case PIR_OP_PTR_ADD:
            allowed = PIR_FLAG_INBOUNDS;
            break;
        case PIR_OP_LOAD: case PIR_OP_STORE:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
            allowed = PIR_FLAG_VOLATILE;
            break;
        case PIR_OP_CALL: case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
            allowed = PIR_FLAG_NOUNWIND;
            break;
        case PIR_OP_CONST: case PIR_OP_COPY: case PIR_OP_ADDR:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR:
        case PIR_OP_POPCNT: case PIR_OP_BSWAP: case PIR_OP_BITREV:
        case PIR_OP_FNEG: case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_SELECT:
        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: case PIR_OP_ADDRSPACECAST:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_ALLOCA_PTR: case PIR_OP_ALLOCA_DYN:
        case PIR_OP_STACKSAVE: case PIR_OP_STACKRESTORE:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_STORE:
        case PIR_OP_ATOMIC_RMW: case PIR_OP_ATOMIC_CMPXCHG: case PIR_OP_FENCE:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_JMP: case PIR_OP_BR: case PIR_OP_SWITCH:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
        case PIR_OP_RET: case PIR_OP_TRAP: case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP_IF:
        case PIR_OP_DBG_DECLARE: case PIR_OP_DBG_VALUE:
            allowed = PIR_FLAG_NONE;
            break;
    }
    if ((f & ~allowed) != 0u) {
        pir_diag_error(v->diag, inst->src_line, 0u, "invalid semantic flag for opcode");
    } else if (popcount_u32(f) > 1u) {
        pir_diag_error(v->diag, inst->src_line, 0u, "conflicting semantic flags on instruction");
    }
}

static void check_operand_kind_and_type(Verifier *v, const PirFunction *fn,
                                        const PirOperand *op, PirType expected,
                                        uint32_t line, const char *ctx);

static bool operand_has_call_meta(const PirOperand *op);

static void check_branch_target(Verifier *v, const PirFunction *fn, const PirInst *inst,
                                const PirBranchTarget *bt, bool allow_ret, bool allow_exn,
                                PirType invoke_ret_ty, const PirType *invoke_ret_types,
                                uint32_t invoke_ret_count) {
    if (bt->target >= fn->blocks.len) {
        pir_diag_error(v->diag, inst->src_line, 0u, "invalid branch target block");
        return;
    }
    if (bt->target == 0u) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "cannot branch to entry block '.%s'", fn->blocks.data[0].label);
        return;
    }
    const PirBlock *dst = &fn->blocks.data[bt->target];
    if (bt->arg_count != dst->params.len) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "block argument count mismatch for '.%s' (expected %u, got %u)",
                       dst->label, dst->params.len, bt->arg_count);
        return;
    }
    uint32_t rc = pir_ret_list_count(invoke_ret_ty, invoke_ret_count);
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        const PirOperand *arg = &bt->args[k];
        if (operand_has_call_meta(arg)) {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "call-site ABI metadata not allowed on branch argument");
        }
        if (dst->params.data[k] >= fn->values.len) continue;
        PirType expected = fn->values.data[dst->params.data[k]].type;
        if (arg->kind == PIR_OPER_INVOKE_RET) {
            if (!allow_ret || rc == 0u) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "'ret' placeholder only valid in non-void invoke 'then' edge");
                continue;
            }
            if (rc >= 2u && !arg->u.invoke_ret.has_index) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "multi-value invoke requires indexed 'ret.0', 'ret.1', ... placeholder");
                continue;
            }
            if (arg->u.invoke_ret.index >= rc) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "invoke 'ret.%u' index out of range (callee returns %u value(s))",
                               arg->u.invoke_ret.index, rc);
                continue;
            }
            PirType actual_rt = pir_ret_list_type(invoke_ret_ty, invoke_ret_types, invoke_ret_count,
                                                  arg->u.invoke_ret.index);
            if (!pir_type_eq(actual_rt, expected) || !pir_type_eq(arg->type, expected)) {
                char b1[64], b2[64];
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "block argument %u type mismatch for '.%s' (expected %s, got %s)",
                               k, dst->label,
                               type_str(v->mod, expected, b1, sizeof(b1)),
                               type_str(v->mod, actual_rt, b2, sizeof(b2)));
            }
            continue;
        } else if (arg->kind == PIR_OPER_INVOKE_EXN) {
            if (!allow_exn) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "'exn' placeholder only valid in invoke 'unwind' edge");
                continue;
            }
            PirType exn_ty = pir_type_scalar(PIR_SCALAR_PTR);
            if (!pir_type_eq(expected, exn_ty) || !pir_type_eq(arg->type, exn_ty)) {
                char b1[64], b2[64];
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "block argument %u 'exn' type mismatch for '.%s' (expected %s, got %s)",
                               k, dst->label,
                               type_str(v->mod, exn_ty, b1, sizeof(b1)),
                               type_str(v->mod, expected, b2, sizeof(b2)));
            }
            continue;
        }
        check_operand_kind_and_type(v, fn, arg, expected, inst->src_line, "branch argument");
    }
}

static void check_call_args(Verifier *v, const PirFunction *fn, const PirInst *inst,
                            const char *callee_name, PirCallingConv callee_cc,
                            const PirParamDecl *params, uint32_t param_count,
                            bool is_variadic, uint32_t first_arg_idx) {
    uint64_t max_sz = max_obj_bytes(v->target);
    uint32_t provided = inst->operand_count - first_arg_idx;
    if ((!is_variadic && provided != param_count) || (is_variadic && provided < param_count)) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "call to '%s': expected %s%u arguments, got %u",
                       callee_name, is_variadic ? "at least " : "", param_count, provided);
        return;
    }
    bool call_has_hir_byval = false;
    bool call_has_lowered_meta = false;
    for (uint32_t i = 0u; i < provided; ++i) {
        const PirOperand *arg = &inst->operands[first_arg_idx + i];
        if (callee_cc != PIR_CC_C && operand_has_call_meta(arg)) {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "call to '%s': C ABI call-site metadata requires cc \"c\"", callee_name);
        }
        if (arg->call_abi == PIR_PARAM_BYVAL) {
            call_has_hir_byval = true;
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids byval at call site");
            }
        }
        if (arg->call_byval_size > 0u || arg->call_byval_align != 0u ||
            arg->call_stack_align != 0u || arg->call_force_stack ||
            arg->call_group_words != 0u) {
            call_has_lowered_meta = true;
        }
        if (arg->call_abi == PIR_PARAM_BYVAL &&
            (arg->call_byval_size > 0u || arg->call_stack_align != 0u ||
             arg->call_force_stack || arg->call_group_words != 0u)) {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "call to '%s': cannot combine byval(@T) with lowered C ABI metadata", callee_name);
        }
        verify_lowered_cabi_meta(v, inst->src_line, "call to ", callee_name,
                                 is_ptr_type(arg->type) &&
                                 arg->kind != PIR_OPER_IMM_INT &&
                                 arg->kind != PIR_OPER_IMM_FLOAT,
                                 arg->call_byval_size, arg->call_byval_align, arg->call_stack_align,
                                 max_sz);
        if (arg->call_attrs != PIR_PATTR_NONE &&
            (arg->call_attrs & ~(uint32_t)(PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u) {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "call to '%s': invalid call-site parameter attribute on argument %u",
                           callee_name, i);
        }
        if (i < param_count) {
            if (arg->call_attrs != PIR_PATTR_NONE) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "call to '%s': signext/zeroext call-site attribute only valid on variadic arguments after '...'",
                               callee_name);
            }
            if (!pir_call_arg_abi_matches_param(arg, &params[i])) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "call to '%s': argument %u ABI metadata mismatches callee parameter",
                               callee_name, i);
            }
            if (arg->call_abi == PIR_PARAM_BYVAL) {
                if (params[i].abi_kind != PIR_PARAM_BYVAL ||
                    !pir_type_eq(arg->call_abi_type, params[i].abi_type)) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "call to '%s': argument %u byval annotation mismatches callee parameter",
                                   callee_name, i);
                }
            }
            if ((params[i].abi_kind == PIR_PARAM_BYVAL || params[i].abi_kind == PIR_PARAM_RETBUF) &&
                (arg->kind == PIR_OPER_IMM_INT || arg->kind == PIR_OPER_IMM_FLOAT)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "call to '%s': byval/retbuf argument %u must be ptr value or symbol",
                               callee_name, i);
            } else if (!pir_type_eq(arg->type, params[i].type)) {
                char b1[64], b2[64];
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "call to '%s': argument %u type mismatch (expected %s, got %s)",
                               callee_name, i,
                               type_str(v->mod, params[i].type, b1, sizeof(b1)),
                               type_str(v->mod, arg->type, b2, sizeof(b2)));
            } else {
                check_operand_kind_and_type(v, fn, arg, params[i].type, inst->src_line, "call argument");
            }
        } else {
            if (arg->call_attrs != PIR_PATTR_NONE) {
                if ((arg->call_attrs & PIR_PATTR_SIGNEXT) != 0u &&
                    (arg->call_attrs & PIR_PATTR_ZEROEXT) != 0u) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "call to '%s': variadic argument %u cannot have both signext and zeroext",
                                   callee_name, i);
                }
                if (arg->call_abi != PIR_PARAM_NORMAL ||
                    arg->type.kind != PIR_TYPE_SCALAR ||
                    (arg->type.u.scalar != PIR_SCALAR_I8 && arg->type.u.scalar != PIR_SCALAR_I16)) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "call to '%s': variadic signext/zeroext only valid on i8/i16 argument",
                                   callee_name);
                }
            }
            if (arg->call_abi == PIR_PARAM_BYVAL) {
                bool ok_abi = (arg->call_abi_type.kind == PIR_TYPE_NAMED_AGG &&
                               arg->call_abi_type.u.agg_id < v->mod->agg_types.len) ||
                              (arg->call_abi_type.kind == PIR_TYPE_SCALAR &&
                               arg->call_abi_type.u.scalar == PIR_SCALAR_VALIST);
                if (!ok_abi) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "byval call argument requires aggregate or va_list type");
                }
                if (!is_ptr_type(arg->type) || arg->kind == PIR_OPER_IMM_INT || arg->kind == PIR_OPER_IMM_FLOAT) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "byval call argument must be ptr value or symbol");
                } else {
                    check_operand_kind_and_type(v, fn, arg, pir_type_scalar(PIR_SCALAR_PTR),
                                                inst->src_line, "byval call argument");
                }
            } else {
                check_ssa_type(v, arg->type, inst->src_line, "variadic call argument");
                check_operand_kind_and_type(v, fn, arg, arg->type, inst->src_line, "variadic call argument");
            }
        }
    }
    if (call_has_hir_byval && call_has_lowered_meta) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "call to '%s': cannot mix HIR byval(@T) with lowered C ABI metadata",
                       callee_name);
    }
}

static void check_dom_operand(Verifier *v, const PirFunction *fn, const PirDom *dom,
                              PirBlockId use_blk, uint32_t use_pos, const uint32_t *inst_pos,
                              const PirBlockId *inst_blk, const PirOperand *op, uint32_t line) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return;
    const PirValueDef *vd = &fn->values.data[op->u.val];
    if (vd->def_block == PIR_INVALID_ID) {
        return; /* Function parameter dominates entire function. */
    }
    if (vd->def_block >= fn->blocks.len) {
        pir_diag_error(v->diag, line, 0u, "use of '%%%s' references invalid defining block", vd->name);
        return;
    }
    if (vd->def_inst != PIR_INVALID_ID) {
        if (vd->def_inst >= fn->insts.len || inst_pos[vd->def_inst] == PIR_INVALID_ID ||
            inst_blk[vd->def_inst] != vd->def_block) {
            pir_diag_error(v->diag, line, 0u,
                           "use of '%%%s' references deleted or detached instruction", vd->name);
            return;
        }
    }
    if (vd->def_block == use_blk) {
        if (vd->def_inst == PIR_INVALID_ID) return; /* Block param of same block. */
        if (inst_pos[vd->def_inst] >= use_pos) {
            pir_diag_error(v->diag, line, 0u,
                           "use of '%%%s' in '.%s' precedes its definition",
                           vd->name, fn->blocks.data[use_blk].label);
        }
        return;
    }
    if (!pir_dom_dominates(dom, vd->def_block, use_blk)) {
        pir_diag_error(v->diag, line, 0u,
                       "use of '%%%s' in '.%s' is not dominated by definition in '.%s'",
                       vd->name, fn->blocks.data[use_blk].label,
                       fn->blocks.data[vd->def_block].label);
    }
}

static void check_result_count(Verifier *v, const PirInst *inst, uint32_t expected) {
    if (inst->results[0] == PIR_INVALID_ID && inst->results[1] != PIR_INVALID_ID) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "instruction has results[1] set without results[0]");
        return;
    }
    uint32_t got = pir_inst_result_count(inst);
    if (got != expected) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "instruction expects %u result(s), got %u", expected, got);
    }
}

static void check_result_type(Verifier *v, const PirFunction *fn,
                              const PirInst *inst, uint32_t idx,
                              PirType expected, const char *ctx) {
    PirValueId rv = pir_inst_result(inst, idx);
    if (rv == PIR_INVALID_ID || rv >= fn->values.len) return;
    PirType actual = fn->values.data[rv].type;
    if (!pir_type_eq(actual, expected)) {
        char b1[64], b2[64];
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "%s result %u type mismatch (expected %s, got %s)",
                       ctx, idx,
                       type_str(v->mod, expected, b1, sizeof(b1)),
                       type_str(v->mod, actual, b2, sizeof(b2)));
    }
}

static void check_op_count(Verifier *v, const PirInst *inst, uint32_t expected) {
    if (inst->operand_count != expected) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "instruction expects %u operand(s), got %u", expected, inst->operand_count);
    }
}

static bool fail_order_valid(PirMemOrder succ, PirMemOrder fail) {
    if (succ == PIR_ORDER_NONE || fail == PIR_ORDER_RELEASE ||
        fail == PIR_ORDER_ACQ_REL || fail == PIR_ORDER_NONE) {
        return false;
    }
    if (fail == PIR_ORDER_RELAXED) return true;
    if (fail == PIR_ORDER_ACQUIRE) {
        return succ == PIR_ORDER_ACQUIRE || succ == PIR_ORDER_ACQ_REL || succ == PIR_ORDER_SEQ_CST;
    }
    if (fail == PIR_ORDER_SEQ_CST) {
        return succ == PIR_ORDER_SEQ_CST;
    }
    return false;
}

static void check_int_imm_range(Verifier *v, uint32_t bits, uint64_t lo, uint64_t hi,
                                bool is_neg, uint32_t line, const char *ctx) {
    if (bits < 128u && hi != 0u) {
        pir_diag_error(v->diag, line, 0u, "128-bit integer immediate out of range for type in %s", ctx);
        return;
    }
    if (bits == 8u || bits == 16u || bits == 32u) {
        uint64_t max_pos = (UINT64_C(1) << bits) - 1u;
        uint64_t max_neg = UINT64_C(1) << (bits - 1u);
        if (is_neg ? (lo > max_neg) : (lo > max_pos)) {
            pir_diag_error(v->diag, line, 0u,
                           "integer immediate out of %u-bit range in %s", bits, ctx);
        }
    } else if (bits == 64u) {
        if (is_neg && lo > (UINT64_C(1) << 63)) {
            pir_diag_error(v->diag, line, 0u,
                           "integer immediate out of 64-bit range in %s", ctx);
        }
    } else if (bits == 128u) {
        if (is_neg && (hi > (UINT64_C(1) << 63) || (hi == (UINT64_C(1) << 63) && lo != 0u))) {
            pir_diag_error(v->diag, line, 0u,
                           "integer immediate out of 128-bit range in %s", ctx);
        }
    }
}

static void check_operand_kind_and_type(Verifier *v, const PirFunction *fn,
                                        const PirOperand *op, PirType expected,
                                        uint32_t line, const char *ctx) {
    if (op->kind == PIR_OPER_VAL) {
        if (op->u.val >= fn->values.len) {
            pir_diag_error(v->diag, line, 0u, "invalid value id in %s", ctx);
            return;
        }
        PirType actual = fn->values.data[op->u.val].type;
        if (!pir_type_eq(actual, expected) || !pir_type_eq(op->type, expected)) {
            pir_diag_error(v->diag, line, 0u, "operand type mismatch on %s", ctx);
        }
    } else if (op->kind == PIR_OPER_IMM_INT) {
        if (!(expected.kind == PIR_TYPE_SCALAR &&
              (pir_scalar_is_int(expected.u.scalar) || expected.u.scalar == PIR_SCALAR_PTR))) {
            pir_diag_error(v->diag, line, 0u, "integer immediate invalid for type in %s", ctx);
        } else {
            if (!(op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) &&
                !pir_type_eq(op->type, expected)) {
                pir_diag_error(v->diag, line, 0u, "integer immediate type mismatch in %s", ctx);
            }
            if (expected.u.scalar == PIR_SCALAR_PTR) {
                if (op->u.imm_int.lo != 0u || op->u.imm_int.hi != 0u || op->u.imm_int.is_negative) {
                    pir_diag_error(v->diag, line, 0u, "only null literal '0' is valid for ptr in %s", ctx);
                }
            } else {
                uint32_t bits = pir_type_bits(expected, v->target ? v->target->ptr_bytes : 8u);
                check_int_imm_range(v, bits, op->u.imm_int.lo, op->u.imm_int.hi,
                                    op->u.imm_int.is_negative, line, ctx);
            }
        }
    } else if (op->kind == PIR_OPER_IMM_FLOAT) {
        if (!(expected.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(expected.u.scalar))) {
            pir_diag_error(v->diag, line, 0u, "float immediate invalid for type in %s", ctx);
        } else {
            if (!(op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) &&
                !pir_type_eq(op->type, expected)) {
                pir_diag_error(v->diag, line, 0u, "float immediate type mismatch in %s", ctx);
            }
            if (expected.u.scalar == PIR_SCALAR_F32 && op->u.imm_float.f32_overflow) {
                pir_diag_error(v->diag, line, 0u, "float literal overflows f32 range in %s", ctx);
            }
        }
    } else if (op->kind == PIR_OPER_SYM) {
        if (!is_ptr_type(expected)) {
            pir_diag_error(v->diag, line, 0u, "symbol operand requires ptr type in %s", ctx);
        } else if (op->has_explicit_type && !pir_type_eq(op->type, expected)) {
            pir_diag_error(v->diag, line, 0u, "symbol operand explicit type mismatch in %s", ctx);
        }
        if (!op->u.sym.name || !has_symbol(v, op->u.sym.name)) {
            pir_diag_error(v->diag, line, 0u, "undefined symbol '@%s' in %s",
                           op->u.sym.name ? op->u.sym.name : "?", ctx);
        } else if (is_ptr_type(expected)) {
            PirType st = sym_ptr_type(v, op);
            if (st.addrspace != expected.addrspace) {
                pir_diag_error(v->diag, line, 0u,
                               "symbol '@%s' address space mismatch (expected ptr(%u), got ptr(%u)) in %s",
                               op->u.sym.name, (unsigned)expected.addrspace,
                               (unsigned)st.addrspace, ctx);
            }
        }
    } else if (op->kind == PIR_OPER_UNDEF) {
        if (expected.kind != PIR_TYPE_SCALAR && expected.kind != PIR_TYPE_VECTOR) {
            pir_diag_error(v->diag, line, 0u, "undef invalid for non-value type in %s", ctx);
        } else if ((expected.kind == PIR_TYPE_SCALAR && expected.u.scalar == PIR_SCALAR_VOID) ||
                   (expected.kind == PIR_TYPE_VECTOR && expected.u.vec == PIR_VEC_NONE)) {
            pir_diag_error(v->diag, line, 0u, "undef cannot have void or invalid vector type in %s", ctx);
        } else if (op->has_explicit_type && !pir_type_eq(op->type, expected)) {
            pir_diag_error(v->diag, line, 0u, "undef explicit type mismatch in %s", ctx);
        }
    }
}

static bool operand_has_call_meta(const PirOperand *op) {
    return op->call_abi != PIR_PARAM_NORMAL ||
           op->call_attrs != PIR_PATTR_NONE ||
           op->call_stack_align != 0u ||
           op->call_byval_size != 0u ||
           op->call_byval_align != 0u ||
           op->call_force_stack ||
           op->call_group_words != 0u;
}

static bool check_cast_src_operand(Verifier *v, const PirFunction *fn,
                                   const PirOperand *op0, bool allow_sym,
                                   uint32_t line, const char *ctx, PirType *out_src) {
    if (op0->kind == PIR_OPER_VAL) {
        if (op0->u.val >= fn->values.len) {
            pir_diag_error(v->diag, line, 0u, "invalid value id in %s", ctx);
            return false;
        }
        *out_src = fn->values.data[op0->u.val].type;
        check_operand_kind_and_type(v, fn, op0, *out_src, line, ctx);
        return true;
    }
    if (op0->kind == PIR_OPER_IMM_INT || op0->kind == PIR_OPER_IMM_FLOAT ||
        op0->kind == PIR_OPER_UNDEF) {
        if (pir_type_is_void(op0->type) ||
            (op0->type.kind == PIR_TYPE_VECTOR && op0->type.u.vec == PIR_VEC_NONE)) {
            pir_diag_error(v->diag, line, 0u,
                           "untyped immediate/undef operand on %s requires explicit source type",
                           ctx);
            return false;
        }
        *out_src = op0->type;
        check_operand_kind_and_type(v, fn, op0, *out_src, line, ctx);
        return true;
    }
    if (op0->kind == PIR_OPER_SYM) {
        if (!allow_sym) {
            pir_diag_error(v->diag, line, 0u, "symbol operand invalid for %s", ctx);
            return false;
        }
        *out_src = op0->has_explicit_type ? op0->type : sym_ptr_type(v, op0);
        check_operand_kind_and_type(v, fn, op0, *out_src, line, ctx);
        return true;
    }
    pir_diag_error(v->diag, line, 0u, "invalid operand kind in %s", ctx);
    return false;
}

typedef struct {
    const char         *name;
    PirCallingConv      cc;
    const PirParamDecl *params;
    uint32_t            param_count;
    bool                is_variadic;
    PirType             ret_type;
    const PirType      *ret_types;
    uint32_t            ret_count;
} ResolvedCallee;

static bool resolve_call_callee(Verifier *v, const PirFunction *fn, const PirInst *inst,
                                bool is_indirect, const char *opname, ResolvedCallee *out) {
    if (is_indirect) {
        if (inst->sig_id >= v->mod->sigs.len) {
            pir_diag_error(v->diag, inst->src_line, 0u, "%s references unknown signature", opname);
            return false;
        }
        if (inst->operand_count < 1u) {
            pir_diag_error(v->diag, inst->src_line, 0u, "%s callee must be ptr", opname);
        } else {
            check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                        inst->src_line, opname);
        }
        const PirSigDef *sig = &v->mod->sigs.data[inst->sig_id];
        out->name        = sig->name;
        out->cc          = sig->cc;
        out->params      = sig->params;
        out->param_count = sig->param_count;
        out->is_variadic = sig->is_variadic;
        out->ret_type    = sig->ret_type;
        out->ret_types   = sig->ret_types;
        out->ret_count   = sig->ret_count;
        return true;
    }
    if (inst->operand_count < 1u || inst->operands[0].kind != PIR_OPER_SYM ||
        !inst->operands[0].u.sym.is_func ||
        inst->operands[0].u.sym.id >= v->mod->funcs.len) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "%s target '@%s' is not a declared function", opname,
                       (inst->operand_count >= 1u && inst->operands[0].kind == PIR_OPER_SYM &&
                        inst->operands[0].u.sym.name) ? inst->operands[0].u.sym.name : "?");
        return false;
    }
    if (inst->operands[0].u.sym.offset != 0) {
        pir_diag_error(v->diag, inst->src_line, 0u, "%s target cannot have non-zero offset", opname);
    }
    const PirFunction *callee = &v->mod->funcs.data[inst->operands[0].u.sym.id];
    if (inst->sig_id != PIR_INVALID_ID) {
        if (inst->sig_id >= v->mod->sigs.len) {
            pir_diag_error(v->diag, inst->src_line, 0u, "%s references unknown signature", opname);
            return false;
        }
        const PirSigDef *sig = &v->mod->sigs.data[inst->sig_id];
        if (sig->cc != callee->cc) {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "%s signature '@%s' calling convention mismatches '@%s'",
                           opname, sig->name, callee->name);
        }
        out->name        = sig->name;
        out->cc          = sig->cc;
        out->params      = sig->params;
        out->param_count = sig->param_count;
        out->is_variadic = sig->is_variadic;
        out->ret_type    = sig->ret_type;
        out->ret_types   = sig->ret_types;
        out->ret_count   = sig->ret_count;
    } else {
        out->name        = callee->name;
        out->cc          = callee->cc;
        out->params      = callee->params;
        out->param_count = callee->param_count;
        out->is_variadic = callee->is_variadic;
        out->ret_type    = callee->ret_type;
        out->ret_types   = callee->ret_types;
        out->ret_count   = callee->ret_count;
    }
    return true;
}

static void check_call_results(Verifier *v, const PirFunction *fn, const PirInst *inst,
                               const ResolvedCallee *rc_info, const char *opname) {
    uint32_t rcnt   = pir_ret_list_count(rc_info->ret_type, rc_info->ret_count);
    uint32_t got_rc = pir_inst_result_count(inst);
    if (got_rc > 0u && got_rc != rcnt) {
        if (rcnt == 0u) {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "cannot assign result of void %s '@%s'", opname, rc_info->name);
        } else {
            pir_diag_error(v->diag, inst->src_line, 0u,
                           "%s '@%s' returns %u value(s), got %u result(s)",
                           opname, rc_info->name, rcnt, got_rc);
        }
    } else {
        for (uint32_t r = 0u; r < got_rc; ++r) {
            PirType exp_rt = pir_ret_list_type(rc_info->ret_type, rc_info->ret_types, rcnt, r);
            check_result_type(v, fn, inst, r, exp_rt, opname);
        }
    }
}

static void check_tailcall_compat(Verifier *v, const PirFunction *fn, const PirInst *inst,
                                  const ResolvedCallee *rc_info, const char *opname) {
    if (rc_info->cc != PIR_CC_INTERNAL || rc_info->is_variadic) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "%s requires non-variadic cc \"internal\" callee", opname);
    }
    uint32_t rcnt  = pir_ret_list_count(rc_info->ret_type, rc_info->ret_count);
    uint32_t fn_rc = pir_fn_ret_count(fn);
    if (rcnt != fn_rc) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "%s return arity (%u) does not match caller (%u)", opname, rcnt, fn_rc);
    } else {
        for (uint32_t r = 0u; r < fn_rc; ++r) {
            if (!pir_type_eq(pir_ret_list_type(rc_info->ret_type, rc_info->ret_types, rcnt, r),
                             pir_fn_ret_type(fn, r))) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "%s return type %u mismatch with caller", opname, r);
            }
        }
    }
}

static void verify_inst(Verifier *v, const PirFunction *fn, const PirInst *inst) {
    check_flags(v, inst);
    uint8_t ptr_bytes = v->target ? v->target->ptr_bytes : 8u;

    if (inst->op != PIR_OP_CALL && inst->op != PIR_OP_CALL_INDIRECT &&
        inst->op != PIR_OP_INVOKE && inst->op != PIR_OP_INVOKE_INDIRECT &&
        inst->op != PIR_OP_TAILCALL && inst->op != PIR_OP_TAILCALL_INDIRECT) {
        for (uint32_t k = 0u; k < inst->operand_count; ++k) {
            if (operand_has_call_meta(&inst->operands[k])) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "call-site ABI metadata not allowed on non-call instruction");
                break;
            }
        }
    } else if (inst->operand_count > 0u && operand_has_call_meta(&inst->operands[0])) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "call-site ABI metadata not allowed on callee operand");
    }

    if (inst->loc_idx != 0u && inst->loc_idx >= fn->locs.len) {
        pir_diag_error(v->diag, inst->src_line, 0u, "instruction references out-of-bounds loc index %u",
                       inst->loc_idx);
    }

    /* Check result slot structural integrity and LIR-legality of defined result types. */
    if (inst->results[0] == PIR_INVALID_ID && inst->results[1] != PIR_INVALID_ID) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "instruction has results[1] set without results[0]");
    }
    if (inst->result_count > 2u && !inst->extra_results) {
        pir_diag_error(v->diag, inst->src_line, 0u,
                       "instruction has result_count %u without extra_results array",
                       inst->result_count);
    }
    uint32_t nres = pir_inst_result_count(inst);
    for (uint32_t r = 0u; r < nres; ++r) {
        PirValueId rv = pir_inst_result(inst, r);
        if (rv == PIR_INVALID_ID) {
            pir_diag_error(v->diag, inst->src_line, 0u, "instruction has missing result[%u] slot", r);
            continue;
        }
        if (rv >= fn->values.len) {
            pir_diag_error(v->diag, inst->src_line, 0u, "invalid result[%u] value id", r);
        } else {
            check_ssa_type(v, fn->values.data[rv].type, inst->src_line, "result");
        }
    }

    switch (inst->op) {
        case PIR_OP_CONST:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            check_ssa_type(v, inst->ty, inst->src_line, "const");
            check_result_type(v, fn, inst, 0u, inst->ty, "const");
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "const requires scalar type (use splat for vectors)");
            }
            if (inst->operand_count == 1u) {
                if (inst->operands[0].kind == PIR_OPER_VAL || inst->operands[0].kind == PIR_OPER_SYM) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "const operand must be an immediate literal (use 'addr @sym' for symbols)");
                } else {
                    check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "const");
                }
            }
            break;

        case PIR_OP_COPY:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            check_ssa_type(v, inst->ty, inst->src_line, "copy");
            check_result_type(v, fn, inst, 0u, inst->ty, "copy");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "copy");
            }
            break;

        case PIR_OP_ADDR:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u && (inst->operands[0].kind != PIR_OPER_SYM ||
                !has_symbol(v, inst->operands[0].u.sym.name))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "addr requires defined @symbol");
            } else if (inst->operand_count == 1u) {
                PirType exp_ptr = sym_ptr_type(v, &inst->operands[0]);
                check_result_type(v, fn, inst, 0u, exp_ptr, "addr");
            }
            break;

        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "integer opcode requires integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "integer op");
            check_result_type(v, fn, inst, 0u, inst->ty, "integer op");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "integer op");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "integer op");
            }
            break;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_ovf_ops) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support *_ovf_* ops");
            }
            check_result_count(v, inst, 2u);
            check_op_count(v, inst, 2u);
            if (!(inst->ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(inst->ty.u.scalar))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "*_ovf_* requires scalar integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "ovf op");
            check_result_type(v, fn, inst, 0u, inst->ty, "*_ovf_*");
            check_result_type(v, fn, inst, 1u, pir_type_scalar(PIR_SCALAR_I8), "*_ovf_*");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "*_ovf_*");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "*_ovf_*");
            }
            break;

        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
            if (v->mode == PIR_VERIFY_LIR && v->target &&
                (!v->target->caps.has_ovf_ops || !v->target->caps.has_add_carry)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support add_carry/sub_borrow");
            }
            check_result_count(v, inst, 2u);
            check_op_count(v, inst, 3u);
            if (!(inst->ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(inst->ty.u.scalar))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "add_carry/sub_borrow requires scalar integer");
            }
            check_lir_type(v, inst->ty, inst->src_line, "carry/borrow op");
            check_result_type(v, fn, inst, 0u, inst->ty, "add_carry/sub_borrow");
            check_result_type(v, fn, inst, 1u, pir_type_scalar(PIR_SCALAR_I8), "add_carry/sub_borrow");
            if (inst->operand_count == 3u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "add_carry/sub_borrow");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "add_carry/sub_borrow");
                check_operand_kind_and_type(v, fn, &inst->operands[2], pir_type_scalar(PIR_SCALAR_I8),
                                            inst->src_line, "add_carry/sub_borrow");
            }
            break;

        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_mul_wide) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support mul_wide_*");
            }
            check_result_count(v, inst, 2u);
            check_op_count(v, inst, 2u);
            if (!is_idx_int(v->target, inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "mul_wide_* requires i32 or i64 (or i16 on 16-bit targets)");
            }
            check_lir_type(v, inst->ty, inst->src_line, "mul_wide_*");
            check_result_type(v, fn, inst, 0u, inst->ty, "mul_wide_*");
            check_result_type(v, fn, inst, 1u, inst->ty, "mul_wide_*");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "mul_wide_*");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "mul_wide_*");
            }
            break;

        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_bitops) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support bitops");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!(inst->ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(inst->ty.u.scalar))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "bitop requires scalar integer");
            }
            if (inst->op == PIR_OP_BSWAP && is_i8_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "bswap is not valid on i8");
            }
            check_lir_type(v, inst->ty, inst->src_line, "bitop");
            check_result_type(v, fn, inst, 0u, inst->ty, "bitop");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "bitop");
            }
            break;

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "float op requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "float op");
            check_result_type(v, fn, inst, 0u, inst->ty, "float op");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "float op");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "float op");
            }
            break;

        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids unlowered neg/not/abs");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "unary integer opcode requires integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "unary integer op");
            check_result_type(v, fn, inst, 0u, inst->ty, "unary integer op");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "unary integer op");
            }
            break;

        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids unlowered min/max/saturating op");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "integer opcode requires integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "integer op");
            check_result_type(v, fn, inst, 0u, inst->ty, "integer op");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "integer op");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "integer op");
            }
            break;

        case PIR_OP_ROTL: case PIR_OP_ROTR:
            if (v->mode == PIR_VERIFY_LIR && v->target &&
                (!v->target->caps.has_hw_rot || inst->ty.kind != PIR_TYPE_SCALAR ||
                 (inst->ty.u.scalar != PIR_SCALAR_I32 && inst->ty.u.scalar != PIR_SCALAR_I64))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support native rotl/rotr for this type");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "rotate requires integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "rotate");
            check_result_type(v, fn, inst, 0u, inst->ty, "rotate");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "rotate");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "rotate");
            }
            break;

        case PIR_OP_BITREV:
            if (v->mode == PIR_VERIFY_LIR && v->target &&
                (!v->target->caps.has_hw_bitrev || inst->ty.kind != PIR_TYPE_SCALAR ||
                 (inst->ty.u.scalar != PIR_SCALAR_I32 && inst->ty.u.scalar != PIR_SCALAR_I64))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support native bitrev for this type");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "bitrev requires integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "bitrev");
            check_result_type(v, fn, inst, 0u, inst->ty, "bitrev");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "bitrev");
            }
            break;

        case PIR_OP_FMIN: case PIR_OP_FMAX:
            if (v->mode == PIR_VERIFY_LIR && v->target &&
                (!v->target->caps.has_hw_fmin_fmax || inst->ty.kind != PIR_TYPE_SCALAR)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support native fmin/fmax for this type");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fmin/fmax requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fmin/fmax");
            check_result_type(v, fn, inst, 0u, inst->ty, "fmin/fmax");
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "fmin/fmax");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "fmin/fmax");
            }
            break;

        case PIR_OP_FABS: case PIR_OP_FSQRT:
            if (v->mode == PIR_VERIFY_LIR && v->target) {
                bool ok_scalar = (inst->ty.kind == PIR_TYPE_SCALAR && v->target->caps.has_hw_fabs_fsqrt);
                bool ok_vec    = (inst->op == PIR_OP_FABS && inst->ty.kind == PIR_TYPE_VECTOR &&
                                  v->target->caps.has_hw_vec_fabs);
                if (!ok_scalar && !ok_vec) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support native fabs/fsqrt for this type");
                }
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fabs/fsqrt requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fabs/fsqrt");
            check_result_type(v, fn, inst, 0u, inst->ty, "fabs/fsqrt");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "fabs/fsqrt");
            }
            break;

        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
            if (v->mode == PIR_VERIFY_LIR && v->target &&
                (!v->target->caps.has_hw_round_fp || inst->ty.kind != PIR_TYPE_SCALAR)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support native floor/ceil/ftrunc/round for this type");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "float rounding op requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "float rounding op");
            check_result_type(v, fn, inst, 0u, inst->ty, "float rounding op");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "float rounding op");
            }
            break;

        case PIR_OP_FMA:
            if (v->mode == PIR_VERIFY_LIR && v->target) {
                bool fma_ok = (inst->ty.kind == PIR_TYPE_SCALAR && v->target->caps.has_hw_fma) ||
                              (inst->ty.kind == PIR_TYPE_VECTOR && v->target->caps.has_hw_vec_fma &&
                               pir_vec_bits(inst->ty.u.vec) <= v->target->caps.max_simd_bits);
                if (!fma_ok) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support native fma for this type");
                }
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 3u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fma requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fma");
            check_result_type(v, fn, inst, 0u, inst->ty, "fma");
            if (inst->operand_count == 3u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "fma");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "fma");
                check_operand_kind_and_type(v, fn, &inst->operands[2], inst->ty, inst->src_line, "fma");
            }
            break;

        case PIR_OP_FNEG:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fneg requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fneg");
            check_result_type(v, fn, inst, 0u, inst->ty, "fneg");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "fneg");
            }
            break;

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_int(inst->ty) && !is_ptr_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "cmp requires integer or ptr type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "cmp");
            {
                PirType exp_res = (inst->ty.kind == PIR_TYPE_VECTOR)
                                  ? pir_type_vec(pir_vec_mask_type(inst->ty.u.vec))
                                  : pir_type_scalar(PIR_SCALAR_I8);
                check_result_type(v, fn, inst, 0u, exp_res, "cmp");
            }
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "cmp");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "cmp");
            }
            break;

        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "signed cmp requires integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "signed cmp");
            {
                PirType exp_res = (inst->ty.kind == PIR_TYPE_VECTOR)
                                  ? pir_type_vec(pir_vec_mask_type(inst->ty.u.vec))
                                  : pir_type_scalar(PIR_SCALAR_I8);
                check_result_type(v, fn, inst, 0u, exp_res, "signed cmp");
            }
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "signed cmp");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "signed cmp");
            }
            break;

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fcmp requires float type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fcmp");
            {
                PirType exp_res = (inst->ty.kind == PIR_TYPE_VECTOR)
                                  ? pir_type_vec(pir_vec_mask_type(inst->ty.u.vec))
                                  : pir_type_scalar(PIR_SCALAR_I8);
                check_result_type(v, fn, inst, 0u, exp_res, "fcmp");
            }
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "fcmp");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "fcmp");
            }
            break;

        case PIR_OP_SELECT:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 3u);
            check_ssa_type(v, inst->ty, inst->src_line, "select");
            check_result_type(v, fn, inst, 0u, inst->ty, "select");
            if (inst->operand_count == 3u) {
                PirType cond_ty = (inst->ty.kind == PIR_TYPE_VECTOR)
                                  ? pir_type_vec(pir_vec_mask_type(inst->ty.u.vec))
                                  : pir_type_scalar(PIR_SCALAR_I8);
                check_operand_kind_and_type(v, fn, &inst->operands[0], cond_ty, inst->src_line, "select condition");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "select value");
                check_operand_kind_and_type(v, fn, &inst->operands[2], inst->ty, inst->src_line, "select value");
            }
            break;

        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "int cast requires integer dst type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "int cast");
            check_result_type(v, fn, inst, 0u, inst->ty, "int cast");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], false,
                                           inst->src_line, "int cast", &src)) {
                    check_lir_type(v, src, inst->src_line, "int cast src");
                    if (!pir_type_is_int(src) || src.kind != inst->ty.kind) {
                        pir_diag_error(v->diag, inst->src_line, 0u, "int cast requires matching int src kind");
                    } else {
                        uint32_t sb = (src.kind == PIR_TYPE_VECTOR)
                                      ? pir_scalar_bits(pir_vec_elem_scalar(src.u.vec), ptr_bytes)
                                      : pir_scalar_bits(src.u.scalar, ptr_bytes);
                        uint32_t db = (inst->ty.kind == PIR_TYPE_VECTOR)
                                      ? pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), ptr_bytes)
                                      : pir_scalar_bits(inst->ty.u.scalar, ptr_bytes);
                        if (src.kind == PIR_TYPE_VECTOR &&
                            pir_vec_lanes(src.u.vec) != pir_vec_lanes(inst->ty.u.vec)) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "vector cast lane count mismatch");
                        }
                        bool has_iptr = (src.kind == PIR_TYPE_SCALAR &&
                                         (src.u.scalar == PIR_SCALAR_IPTR || inst->ty.u.scalar == PIR_SCALAR_IPTR));
                        bool bad_dir  = has_iptr
                                        ? (inst->op == PIR_OP_TRUNC ? (db > sb) : (db < sb))
                                        : (inst->op == PIR_OP_TRUNC ? (db >= sb) : (db <= sb));
                        if (bad_dir) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "invalid integer cast bit-width direction");
                        }
                    }
                }
            }
            break;

        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'icvt_s'/'icvt_u'");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "icvt_s/icvt_u requires integer dst type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "icvt");
            check_result_type(v, fn, inst, 0u, inst->ty, "icvt");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], false,
                                           inst->src_line, "icvt", &src)) {
                    check_lir_type(v, src, inst->src_line, "icvt src");
                    if (!pir_type_is_int(src) || src.kind != inst->ty.kind) {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "icvt_s/icvt_u requires matching int src kind");
                    } else if (src.kind == PIR_TYPE_VECTOR &&
                               pir_vec_lanes(src.u.vec) != pir_vec_lanes(inst->ty.u.vec)) {
                        pir_diag_error(v->diag, inst->src_line, 0u, "vector icvt lane count mismatch");
                    }
                }
            }
            break;

        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fpext/fptrunc requires float dst");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fp cast");
            check_result_type(v, fn, inst, 0u, inst->ty, "fp cast");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], false,
                                           inst->src_line, "fp cast", &src)) {
                    check_lir_type(v, src, inst->src_line, "fp cast src");
                    if (!pir_type_is_float(src) || src.kind != inst->ty.kind) {
                        pir_diag_error(v->diag, inst->src_line, 0u, "fpext/fptrunc requires float src");
                    } else {
                        PirScalarType ss = (src.kind == PIR_TYPE_VECTOR) ? pir_vec_elem_scalar(src.u.vec) : src.u.scalar;
                        PirScalarType ds = (inst->ty.kind == PIR_TYPE_VECTOR) ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                        if (src.kind == PIR_TYPE_VECTOR &&
                            pir_vec_lanes(src.u.vec) != pir_vec_lanes(inst->ty.u.vec)) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "vector fp cast lane mismatch");
                        }
                        uint32_t sbits = pir_scalar_bits(ss, ptr_bytes);
                        uint32_t dbits = pir_scalar_bits(ds, ptr_bytes);
                        if (inst->op == PIR_OP_FPEXT && dbits <= sbits) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "fpext requires wider float dst than src");
                        }
                        if (inst->op == PIR_OP_FPTRUNC && dbits >= sbits) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "fptrunc requires narrower float dst than src");
                        }
                    }
                }
            }
            break;

        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_int(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "fptosi/fptoui requires integer dst");
            }
            check_lir_type(v, inst->ty, inst->src_line, "fpto*");
            check_result_type(v, fn, inst, 0u, inst->ty, "fpto*");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], false,
                                           inst->src_line, "fpto*", &src)) {
                    check_lir_type(v, src, inst->src_line, "fpto* src");
                    if (!pir_type_is_float(src) || src.kind != inst->ty.kind ||
                        (src.kind == PIR_TYPE_VECTOR &&
                         pir_vec_lanes(src.u.vec) != pir_vec_lanes(inst->ty.u.vec))) {
                        pir_diag_error(v->diag, inst->src_line, 0u, "fptosi/fptoui requires matching float src");
                    }
                }
            }
            break;

        case PIR_OP_SITOFP: case PIR_OP_UITOFP:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!pir_type_is_float(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "sitofp/uitofp requires float dst");
            }
            check_lir_type(v, inst->ty, inst->src_line, "*tofp");
            check_result_type(v, fn, inst, 0u, inst->ty, "*tofp");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], false,
                                           inst->src_line, "*tofp", &src)) {
                    check_lir_type(v, src, inst->src_line, "*tofp src");
                    if (!pir_type_is_int(src) || src.kind != inst->ty.kind ||
                        (src.kind == PIR_TYPE_VECTOR &&
                         pir_vec_lanes(src.u.vec) != pir_vec_lanes(inst->ty.u.vec))) {
                        pir_diag_error(v->diag, inst->src_line, 0u, "sitofp/uitofp requires matching int src");
                    }
                }
            }
            break;

        case PIR_OP_PTRTOINT:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!is_idx_int(v->target, inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "ptrtoint dst must be i32, i64, or iptr");
            }
            check_lir_type(v, inst->ty, inst->src_line, "ptrtoint");
            check_result_type(v, fn, inst, 0u, inst->ty, "ptrtoint");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], true,
                                           inst->src_line, "ptrtoint", &src) &&
                    !is_ptr_type(src)) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "ptrtoint src must be ptr");
                }
            }
            break;

        case PIR_OP_INTTOPTR:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!is_ptr_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "inttoptr dst must be ptr");
            }
            check_result_type(v, fn, inst, 0u, inst->ty, "inttoptr");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], false,
                                           inst->src_line, "inttoptr", &src)) {
                    if (!is_idx_int(v->target, src)) {
                        pir_diag_error(v->diag, inst->src_line, 0u, "inttoptr src must be i32, i64, or iptr");
                    } else {
                        check_lir_type(v, src, inst->src_line, "inttoptr");
                    }
                }
            }
            break;

        case PIR_OP_ADDRSPACECAST:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!is_ptr_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "addrspacecast dst must be ptr");
            }
            check_result_type(v, fn, inst, 0u, inst->ty, "addrspacecast");
            if (inst->operand_count == 1u) {
                PirType src;
                if (check_cast_src_operand(v, fn, &inst->operands[0], true,
                                           inst->src_line, "addrspacecast", &src) &&
                    !is_ptr_type(src)) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "addrspacecast src must be ptr");
                }
            }
            break;

        case PIR_OP_BITCAST:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            check_ssa_type(v, inst->ty, inst->src_line, "bitcast");
            check_result_type(v, fn, inst, 0u, inst->ty, "bitcast");
            if (inst->operand_count == 1u) {
                const PirOperand *op0 = &inst->operands[0];
                PirType src;
                if (op0->kind == PIR_OPER_SYM && !is_ptr_type(inst->ty)) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "symbol operand in bitcast requires ptr destination type");
                } else if (check_cast_src_operand(v, fn, op0, true,
                                                  inst->src_line, "bitcast", &src)) {
                    check_lir_type(v, src, inst->src_line, "bitcast src");
                    uint32_t sb = pir_type_bits(src, ptr_bytes);
                    uint32_t db = pir_type_bits(inst->ty, ptr_bytes);
                    if (sb == 0u || sb != db) {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "bitcast bit-width mismatch (%u vs %u)", sb, db);
                    }
                    if (is_ptr_type(src) && is_ptr_type(inst->ty) &&
                        src.addrspace != inst->ty.addrspace) {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "bitcast cannot change pointer address space (use addrspacecast)");
                    }
                }
            }
            break;

        case PIR_OP_SPLAT:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!is_valid_vec_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "splat requires valid vector type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "splat");
                check_result_type(v, fn, inst, 0u, inst->ty, "splat");
                PirType elem = pir_type_scalar(pir_vec_elem_scalar(inst->ty.u.vec));
                if (inst->operand_count == 1u) {
                    check_operand_kind_and_type(v, fn, &inst->operands[0], elem, inst->src_line, "splat");
                }
            }
            break;

        case PIR_OP_EXTRACT:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!is_valid_vec_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "extract requires valid vector type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "extract");
                PirType elem = pir_type_scalar(pir_vec_elem_scalar(inst->ty.u.vec));
                check_result_type(v, fn, inst, 0u, elem, "extract");
                if (inst->operand_count == 1u) {
                    check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "extract");
                }
                if (inst->imm_u64 >= pir_vec_lanes(inst->ty.u.vec)) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "extract lane index out of bounds");
                }
            }
            break;

        case PIR_OP_INSERT:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!is_valid_vec_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "insert requires valid vector type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "insert");
                check_result_type(v, fn, inst, 0u, inst->ty, "insert");
                PirType elem = pir_type_scalar(pir_vec_elem_scalar(inst->ty.u.vec));
                if (inst->operand_count == 2u) {
                    check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "insert");
                    check_operand_kind_and_type(v, fn, &inst->operands[1], elem, inst->src_line, "insert");
                }
                if (inst->imm_u64 >= pir_vec_lanes(inst->ty.u.vec)) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "insert lane index out of bounds");
                }
            }
            break;

        case PIR_OP_SHUFFLE:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!is_valid_vec_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "shuffle requires valid vector type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "shuffle");
                check_result_type(v, fn, inst, 0u, inst->ty, "shuffle");
                uint32_t lanes = pir_vec_lanes(inst->ty.u.vec);
                if (inst->operand_count == 2u) {
                    check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "shuffle");
                    check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "shuffle");
                }
                if (inst->shuffle_len != lanes) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "shuffle mask length %u does not match %u lanes",
                                   inst->shuffle_len, lanes);
                } else if (!inst->shuffle_mask) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "shuffle missing lane mask");
                } else {
                    for (uint32_t k = 0u; k < inst->shuffle_len; ++k) {
                        if (inst->shuffle_mask[k] >= 2u * lanes) {
                            pir_diag_error(v->diag, inst->src_line, 0u,
                                           "shuffle mask index %u out of bounds (max %u)",
                                           (unsigned)inst->shuffle_mask[k], 2u * lanes - 1u);
                        }
                    }
                }
            }
            break;

        case PIR_OP_ALLOCA:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids typed 'alloca' (use alloca.ptr)");
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 0u);
            check_result_type(v, fn, inst, 0u, pir_type_scalar(PIR_SCALAR_PTR), "alloca");
            if (inst->aux_type.kind == PIR_TYPE_SCALAR && inst->aux_type.u.scalar == PIR_SCALAR_VOID) {
                pir_diag_error(v->diag, inst->src_line, 0u, "cannot alloca void");
            } else if (inst->aux_type.kind == PIR_TYPE_VECTOR && inst->aux_type.u.vec == PIR_VEC_NONE) {
                pir_diag_error(v->diag, inst->src_line, 0u, "cannot alloca invalid vector type");
            } else if (inst->aux_type.kind == PIR_TYPE_NAMED_AGG &&
                       inst->aux_type.u.agg_id >= v->mod->agg_types.len) {
                pir_diag_error(v->diag, inst->src_line, 0u, "alloca references unknown aggregate type");
            }
            if (inst->align != 0u && !align_valid_u32(inst->align)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "alignment %u is not a valid power of two", inst->align);
            }
            break;

        case PIR_OP_ALLOCA_PTR:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 0u);
            check_result_type(v, fn, inst, 0u, pir_type_scalar(PIR_SCALAR_PTR), "alloca.ptr");
            if (inst->imm_u64 > max_obj_bytes(v->target)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "alloca.ptr byte size %" PRIu64 " exceeds maximum",
                               inst->imm_u64);
            }
            if (!align_valid_u32(inst->align)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "alignment %u is not a valid power of two", inst->align);
            } else {
                uint32_t native_al = pir_target_max_native_alloca_align(v->target);
                if (inst->align > native_al) {
                    uint64_t max_b = max_obj_bytes(v->target);
                    uint64_t pad   = (uint64_t)(inst->align - native_al);
                    if (pad >= max_b || inst->imm_u64 > max_b - pad) {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "overaligned alloca.ptr size %" PRIu64 " (align %u) exceeds maximum",
                                       inst->imm_u64, inst->align);
                    }
                }
            }
            break;

        case PIR_OP_ALLOCA_DYN:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            check_result_type(v, fn, inst, 0u, pir_type_scalar(PIR_SCALAR_PTR), "alloca_dyn");
            if (inst->operand_count == 1u) {
                if (!is_idx_int(v->target, inst->operands[0].type)) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "alloca_dyn size must be a valid index integer");
                } else {
                    check_lir_type(v, inst->operands[0].type, inst->src_line, "alloca_dyn");
                    check_operand_kind_and_type(v, fn, &inst->operands[0], inst->operands[0].type,
                                                inst->src_line, "alloca_dyn");
                }
            }
            if (!align_valid_u32(inst->align)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "alignment %u is not a valid power of two", inst->align);
            }
            break;

        case PIR_OP_STACKSAVE:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 0u);
            check_result_type(v, fn, inst, 0u, pir_type_scalar(PIR_SCALAR_PTR), "stacksave");
            break;

        case PIR_OP_STACKRESTORE:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "stackrestore");
            }
            break;

        case PIR_OP_FIELD_PTR:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'field_ptr'");
                break;
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u) {
                PirType base_ty = ptr_op_expect(v, fn, &inst->operands[0]);
                check_operand_kind_and_type(v, fn, &inst->operands[0], base_ty,
                                            inst->src_line, "field_ptr");
                check_ptr_result_addrspace(v, fn, inst, base_ty, "field_ptr");
            }
            if (inst->aux_type.kind != PIR_TYPE_NAMED_AGG ||
                inst->aux_type.u.agg_id >= v->mod->agg_types.len) {
                pir_diag_error(v->diag, inst->src_line, 0u, "field_ptr requires struct/union @Type");
            } else {
                const PirAggDef *agg = &v->mod->agg_types.data[inst->aux_type.u.agg_id];
                if (agg->kind == PIR_AGG_ARRAY) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "field_ptr cannot index array type");
                } else if (inst->imm_u64 >= agg->field_count) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "field_ptr index %" PRIu64 " out of bounds for '@%s' (%u fields)",
                                   inst->imm_u64, agg->name ? agg->name : "anon", agg->field_count);
                }
            }
            break;

        case PIR_OP_ELEM_PTR:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'elem_ptr'");
                break;
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (inst->aux_type.kind == PIR_TYPE_SCALAR && inst->aux_type.u.scalar == PIR_SCALAR_VOID) {
                pir_diag_error(v->diag, inst->src_line, 0u, "elem_ptr element type cannot be void");
            } else if (inst->aux_type.kind == PIR_TYPE_VECTOR && inst->aux_type.u.vec == PIR_VEC_NONE) {
                pir_diag_error(v->diag, inst->src_line, 0u, "elem_ptr element type cannot be invalid vector");
            } else if (inst->aux_type.kind == PIR_TYPE_NAMED_AGG &&
                       inst->aux_type.u.agg_id >= v->mod->agg_types.len) {
                pir_diag_error(v->diag, inst->src_line, 0u, "elem_ptr references unknown aggregate type");
            }
            if (inst->operand_count == 2u) {
                PirType base_ty = ptr_op_expect(v, fn, &inst->operands[0]);
                check_operand_kind_and_type(v, fn, &inst->operands[0], base_ty,
                                            inst->src_line, "elem_ptr");
                check_ptr_result_addrspace(v, fn, inst, base_ty, "elem_ptr");
                if (!is_idx_int(v->target, inst->operands[1].type)) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "elem_ptr requires (ptr, i32|i64|iptr)");
                } else {
                    check_operand_kind_and_type(v, fn, &inst->operands[1], inst->operands[1].type,
                                                inst->src_line, "elem_ptr");
                }
            }
            break;

        case PIR_OP_PTR_ADD:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!is_idx_int(v->target, inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "ptr_add index type must be i32, i64, or iptr");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "ptr_add");
            }
            if (inst->operand_count == 2u) {
                PirType base_ty = ptr_op_expect(v, fn, &inst->operands[0]);
                check_operand_kind_and_type(v, fn, &inst->operands[0], base_ty,
                                            inst->src_line, "ptr_add");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "ptr_add");
                check_ptr_result_addrspace(v, fn, inst, base_ty, "ptr_add");
            }
            break;

        case PIR_OP_LOAD:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            check_ssa_type(v, inst->ty, inst->src_line, "load");
            check_result_type(v, fn, inst, 0u, inst->ty, "load");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], ptr_op_expect(v, fn, &inst->operands[0]),
                                            inst->src_line, "load");
            }
            if (!align_valid_u32(inst->align)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "alignment %u is not a valid power of two", inst->align);
            }
            break;

        case PIR_OP_STORE:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 2u);
            check_ssa_type(v, inst->ty, inst->src_line, "store");
            if (inst->operand_count == 2u) {
                PirType pt = ptr_op_expect(v, fn, &inst->operands[1]);
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "store");
                check_operand_kind_and_type(v, fn, &inst->operands[1], pt,
                                            inst->src_line, "store");
                if (v->target && v->target->readonly_addrspace != 0u &&
                    pt.addrspace == v->target->readonly_addrspace) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "cannot store to read-only address space ptr(%u)",
                                   (unsigned)pt.addrspace);
                }
            }
            if (!align_valid_u32(inst->align)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "alignment %u is not a valid power of two", inst->align);
            }
            break;

        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only memcpy/memmove/memset");
                break;
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 3u);
            if (inst->operand_count == 3u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "mem*");
                check_operand_kind_and_type(v, fn, &inst->operands[1],
                                            inst->op == PIR_OP_MEMSET ? pir_type_scalar(PIR_SCALAR_I8)
                                                                      : pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "mem*");
                if (!is_idx_int(v->target, inst->operands[2].type)) {
                    pir_diag_error(v->diag, inst->src_line, 0u, "mem* operand type mismatch");
                } else {
                    check_operand_kind_and_type(v, fn, &inst->operands[2], inst->operands[2].type,
                                                inst->src_line, "mem*");
                }
            }
            if (!align_valid_u32(inst->align)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "alignment %u is not a valid power of two", inst->align);
            }
            break;

        case PIR_OP_ATOMIC_LOAD:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            if (!is_atomic_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid atomic_load type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "atomic_load");
                check_result_type(v, fn, inst, 0u, inst->ty, "atomic_load");
            }
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "atomic_load");
            }
            if (inst->order != PIR_ORDER_RELAXED && inst->order != PIR_ORDER_ACQUIRE &&
                inst->order != PIR_ORDER_SEQ_CST) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid memory ordering for atomic_load");
            }
            break;

        case PIR_OP_ATOMIC_STORE:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 2u);
            if (!is_atomic_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid atomic_store type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "atomic_store");
            }
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "atomic_store");
                check_operand_kind_and_type(v, fn, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "atomic_store");
            }
            if (inst->order != PIR_ORDER_RELAXED && inst->order != PIR_ORDER_RELEASE &&
                inst->order != PIR_ORDER_SEQ_CST) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid memory ordering for atomic_store");
            }
            break;

        case PIR_OP_ATOMIC_RMW:
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 2u);
            if (!is_atomic_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid atomic_rmw type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "atomic_rmw");
                check_result_type(v, fn, inst, 0u, inst->ty, "atomic_rmw");
            }
            if (v->mode == PIR_VERIFY_LIR &&
                (inst->rmw_op == PIR_RMW_NAND ||
                 inst->rmw_op == PIR_RMW_MIN_S || inst->rmw_op == PIR_RMW_MIN_U ||
                 inst->rmw_op == PIR_RMW_MAX_S || inst->rmw_op == PIR_RMW_MAX_U)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "LIR forbids unlowered atomic_rmw nand/min/max");
            }
            if (is_ptr_type(inst->ty) && inst->rmw_op != PIR_RMW_XCHG) {
                pir_diag_error(v->diag, inst->src_line, 0u, "only atomic_rmw.xchg is valid on ptr");
            }
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "atomic_rmw");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "atomic_rmw");
            }
            if (inst->order == PIR_ORDER_NONE) {
                pir_diag_error(v->diag, inst->src_line, 0u, "missing memory ordering for atomic_rmw");
            }
            break;

        case PIR_OP_ATOMIC_CMPXCHG:
            check_result_count(v, inst, 2u);
            check_op_count(v, inst, 3u);
            if (!is_atomic_type(inst->ty)) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid atomic_cmpxchg type");
            } else {
                check_lir_type(v, inst->ty, inst->src_line, "atomic_cmpxchg");
                check_result_type(v, fn, inst, 0u, inst->ty, "atomic_cmpxchg");
                check_result_type(v, fn, inst, 1u, pir_type_scalar(PIR_SCALAR_I8), "atomic_cmpxchg");
            }
            if (inst->operand_count == 3u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "atomic_cmpxchg");
                check_operand_kind_and_type(v, fn, &inst->operands[1], inst->ty, inst->src_line, "atomic_cmpxchg");
                check_operand_kind_and_type(v, fn, &inst->operands[2], inst->ty, inst->src_line, "atomic_cmpxchg");
            }
            if (!fail_order_valid(inst->order, inst->fail_order)) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "invalid atomic_cmpxchg failure ordering (cannot be release/acq_rel or stronger than success)");
            }
            break;

        case PIR_OP_FENCE:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 0u);
            if (inst->order != PIR_ORDER_ACQUIRE && inst->order != PIR_ORDER_RELEASE &&
                inst->order != PIR_ORDER_ACQ_REL && inst->order != PIR_ORDER_SEQ_CST) {
                pir_diag_error(v->diag, inst->src_line, 0u, "invalid memory ordering for fence");
            }
            break;

        case PIR_OP_VA_START:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (!fn->is_variadic || fn->cc != PIR_CC_C) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "va_start is only valid inside a variadic cc \"c\" function");
            }
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_start");
            }
            break;

        case PIR_OP_VA_ARG:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'va_arg'");
                break;
            }
            check_result_count(v, inst, 1u);
            check_op_count(v, inst, 1u);
            check_ssa_type(v, inst->ty, inst->src_line, "va_arg");
            check_result_type(v, fn, inst, 0u, inst->ty, "va_arg");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_arg");
            }
            break;

        case PIR_OP_VA_ARG_BUF:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'va_arg_buf'");
                break;
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 2u);
            if (inst->aux_type.kind != PIR_TYPE_NAMED_AGG ||
                inst->aux_type.u.agg_id >= v->mod->agg_types.len) {
                pir_diag_error(v->diag, inst->src_line, 0u, "va_arg_buf requires aggregate type");
            }
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_arg_buf");
                check_operand_kind_and_type(v, fn, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_arg_buf");
            }
            break;

        case PIR_OP_VA_COPY:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'va_copy'");
                break;
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 2u);
            if (inst->operand_count == 2u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_copy");
                check_operand_kind_and_type(v, fn, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_copy");
            }
            break;

        case PIR_OP_VA_END:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'va_end'");
                break;
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "va_end");
            }
            break;

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT: {
            bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
            const char *opname = is_ind ? "call_indirect" : "call";
            ResolvedCallee rc_info;
            if (!resolve_call_callee(v, fn, inst, is_ind, opname, &rc_info)) break;
            check_call_args(v, fn, inst, rc_info.name, rc_info.cc, rc_info.params,
                            rc_info.param_count, rc_info.is_variadic, 1u);
            check_call_results(v, fn, inst, &rc_info, opname);
            break;
        }

        case PIR_OP_TRAP_IF:
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_trap_if) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support trap_if");
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8),
                                            inst->src_line, "trap_if condition");
            }
            break;

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (inst->dbg_var == PIR_INVALID_ID || inst->dbg_var >= v->mod->dbg_recs.len ||
                v->mod->dbg_recs.data[inst->dbg_var].kind != PIR_DBG_VAR) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "%s requires a valid dbg_var reference",
                               inst->op == PIR_OP_DBG_DECLARE ? "dbg_declare" : "dbg_value");
            }
            if (inst->operand_count == 1u) {
                const PirOperand *op0 = &inst->operands[0];
                if (inst->op == PIR_OP_DBG_DECLARE) {
                    if (op0->kind == PIR_OPER_VAL) {
                        if (op0->u.val >= fn->values.len) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "invalid value id in dbg_declare");
                        } else {
                            PirType vt = fn->values.data[op0->u.val].type;
                            if (!is_ptr_type(vt)) {
                                pir_diag_error(v->diag, inst->src_line, 0u,
                                               "dbg_declare operand must have ptr type");
                            } else {
                                check_operand_kind_and_type(v, fn, op0, vt, inst->src_line, "dbg_declare");
                            }
                        }
                    } else if (op0->kind == PIR_OPER_SYM) {
                        PirType st = sym_ptr_type(v, op0);
                        check_operand_kind_and_type(v, fn, op0, st, inst->src_line, "dbg_declare");
                    } else if (op0->kind == PIR_OPER_UNDEF) {
                        if (op0->has_explicit_type && !is_ptr_type(op0->type)) {
                            pir_diag_error(v->diag, inst->src_line, 0u,
                                           "dbg_declare undef operand must have ptr type");
                        }
                    } else {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "dbg_declare operand must be a ptr value, @sym, or undef");
                    }
                } else {
                    if (op0->kind == PIR_OPER_VAL) {
                        if (op0->u.val >= fn->values.len) {
                            pir_diag_error(v->diag, inst->src_line, 0u, "invalid value id in dbg_value");
                        } else {
                            PirType vt = fn->values.data[op0->u.val].type;
                            check_ssa_type(v, vt, inst->src_line, "dbg_value");
                            check_operand_kind_and_type(v, fn, op0, vt, inst->src_line, "dbg_value");
                        }
                    } else if (op0->kind == PIR_OPER_IMM_INT || op0->kind == PIR_OPER_IMM_FLOAT ||
                               op0->kind == PIR_OPER_UNDEF) {
                        if (check_ssa_type(v, op0->type, inst->src_line, "dbg_value")) {
                            check_operand_kind_and_type(v, fn, op0, op0->type, inst->src_line, "dbg_value");
                        }
                    } else if (op0->kind == PIR_OPER_SYM) {
                        PirType st = op0->has_explicit_type ? op0->type : sym_ptr_type(v, op0);
                        if (check_ssa_type(v, st, inst->src_line, "dbg_value")) {
                            check_operand_kind_and_type(v, fn, op0, st, inst->src_line, "dbg_value");
                        }
                    } else {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "dbg_value operand must be an SSA value, immediate, @sym, or undef");
                    }
                }
            }
            break;

        case PIR_OP_TAILCALL:
        case PIR_OP_TAILCALL_INDIRECT: {
            bool is_ind = (inst->op == PIR_OP_TAILCALL_INDIRECT);
            const char *opname = is_ind ? "tailcall_indirect" : "tailcall";
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_tailcall) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support %s", opname);
            }
            check_result_count(v, inst, 0u);
            ResolvedCallee rc_info;
            if (!resolve_call_callee(v, fn, inst, is_ind, opname, &rc_info)) break;
            check_tailcall_compat(v, fn, inst, &rc_info, opname);
            check_call_args(v, fn, inst, rc_info.name, rc_info.cc, rc_info.params,
                            rc_info.param_count, rc_info.is_variadic, 1u);
            break;
        }

        case PIR_OP_JMP:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 0u);
            check_branch_target(v, fn, inst, &inst->targets[0], false, false,
                                pir_type_scalar(PIR_SCALAR_VOID), NULL, 0u);
            break;

        case PIR_OP_BR:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8),
                                            inst->src_line, "br condition");
            }
            check_branch_target(v, fn, inst, &inst->targets[0], false, false,
                                pir_type_scalar(PIR_SCALAR_VOID), NULL, 0u);
            check_branch_target(v, fn, inst, &inst->targets[1], false, false,
                                pir_type_scalar(PIR_SCALAR_VOID), NULL, 0u);
            break;

        case PIR_OP_SWITCH: {
            if (v->mode == PIR_VERIFY_LIR && v->target && !v->target->caps.has_switch) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR target does not support switch");
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (!(inst->ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(inst->ty.u.scalar))) {
                pir_diag_error(v->diag, inst->src_line, 0u, "switch requires scalar integer type");
            }
            check_lir_type(v, inst->ty, inst->src_line, "switch");
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], inst->ty, inst->src_line, "switch");
            }
            check_branch_target(v, fn, inst, &inst->targets[0], false, false,
                                pir_type_scalar(PIR_SCALAR_VOID), NULL, 0u);
            bool any_range = false;
            for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                if (inst->switch_cases[c].is_range) any_range = true;
            }
            if (any_range && v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids unlowered switch range cases");
            }
            uint32_t sw_bits = (inst->ty.kind == PIR_TYPE_SCALAR &&
                                pir_scalar_is_int(inst->ty.u.scalar))
                               ? pir_scalar_bits(inst->ty.u.scalar, ptr_bytes) : 0u;
            bool bounds_ok = true;
            for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                const PirSwitchCase *sc = &inst->switch_cases[c];
                check_branch_target(v, fn, inst, &sc->target, false, false,
                                    pir_type_scalar(PIR_SCALAR_VOID), NULL, 0u);
                if (sw_bits == 0u) continue;
                if (sc->is_range) {
                    if (sc->is_signed_range) {
                        if (!check_switch_signed_bound(sw_bits, sc->lo_hi, sc->lo_lo, sc->lo_neg) ||
                            !check_switch_signed_bound(sw_bits, sc->hi_hi, sc->hi_lo, sc->hi_neg)) {
                            pir_diag_error(v->diag, inst->src_line, 0u,
                                           "switch .range_s bound out of signed %u-bit range", sw_bits);
                            bounds_ok = false;
                        } else if (cmp_switch_signed_128(sc->lo_hi, sc->lo_lo, sc->lo_neg,
                                                         sc->hi_hi, sc->hi_lo, sc->hi_neg) > 0) {
                            pir_diag_error(v->diag, inst->src_line, 0u,
                                           "switch .range_s lower bound exceeds upper bound");
                            bounds_ok = false;
                        }
                    } else {
                        if (sc->lo_neg || sc->hi_neg) {
                            pir_diag_error(v->diag, inst->src_line, 0u,
                                           "switch .range_u forbids negative bounds");
                            bounds_ok = false;
                        } else if (!check_switch_unsigned_bound(sw_bits, sc->lo_hi, sc->lo_lo, false) ||
                                   !check_switch_unsigned_bound(sw_bits, sc->hi_hi, sc->hi_lo, false)) {
                            pir_diag_error(v->diag, inst->src_line, 0u,
                                           "switch .range_u bound out of unsigned %u-bit range", sw_bits);
                            bounds_ok = false;
                        } else {
                            SwitchU128 vlo = { sc->lo_hi, sc->lo_lo };
                            SwitchU128 vhi = { sc->hi_hi, sc->hi_lo };
                            if (cmp_u128(vlo, vhi) > 0) {
                                pir_diag_error(v->diag, inst->src_line, 0u,
                                               "switch .range_u lower bound exceeds upper bound");
                                bounds_ok = false;
                            }
                        }
                    }
                    continue;
                }
                if (!check_switch_case_bound(sw_bits, sc->lo_hi, sc->lo_lo, sc->lo_neg)) {
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "switch case constant out of range for %u-bit switch", sw_bits);
                    bounds_ok = false;
                }
            }
            if (bounds_ok && sw_bits > 0u && inst->switch_case_count > 1u) {
                SwitchU128Interval stack_ivs[32];
                SwitchU128Interval *ivs = (inst->switch_case_count <= 16u)
                    ? stack_ivs
                    : (SwitchU128Interval *)malloc((size_t)inst->switch_case_count * 2u * sizeof(SwitchU128Interval));
                if (!ivs) abort();
                SwitchU128 max_u  = switch_max_u128(sw_bits);
                SwitchU128 zero_u = { 0u, 0u };
                uint32_t niv = 0u;
                for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                    const PirSwitchCase *sc = &inst->switch_cases[c];
                    SwitchU128 ulo = switch_to_u128(sc->lo_hi, sc->lo_lo, sc->lo_neg, sw_bits);
                    SwitchU128 uhi = sc->is_range
                                     ? switch_to_u128(sc->hi_hi, sc->hi_lo, sc->hi_neg, sw_bits)
                                     : ulo;
                    if (cmp_u128(ulo, uhi) <= 0) {
                        ivs[niv].lo = ulo; ivs[niv].hi = uhi; niv++;
                    } else {
                        /* Signed range crossing 0 (e.g. -5..5) splits into [ulo, max_u] and [0, uhi]. */
                        ivs[niv].lo = ulo;    ivs[niv].hi = max_u; niv++;
                        ivs[niv].lo = zero_u; ivs[niv].hi = uhi;   niv++;
                    }
                }
                qsort(ivs, niv, sizeof(SwitchU128Interval), cmp_switch_u128_interval);
                for (uint32_t k = 1u; k < niv; ++k) {
                    if (cmp_u128(ivs[k].lo, ivs[k - 1u].hi) <= 0) {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       any_range ? "overlapping or duplicate switch case range"
                                                 : "duplicate switch case constant");
                        break;
                    }
                }
                if (ivs != stack_ivs) free(ivs);
            }
            break;
        }

        case PIR_OP_INVOKE:
        case PIR_OP_INVOKE_INDIRECT: {
            bool is_ind = (inst->op == PIR_OP_INVOKE_INDIRECT);
            const char *opname = is_ind ? "invoke_indirect" : "invoke";
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only '%s'", opname);
                break;
            }
            check_result_count(v, inst, 0u);
            ResolvedCallee rc_info;
            if (!resolve_call_callee(v, fn, inst, is_ind, opname, &rc_info)) break;
            check_call_args(v, fn, inst, rc_info.name, rc_info.cc, rc_info.params,
                            rc_info.param_count, rc_info.is_variadic, 1u);
            check_branch_target(v, fn, inst, &inst->targets[0], true, false,
                                rc_info.ret_type, rc_info.ret_types, rc_info.ret_count);
            check_branch_target(v, fn, inst, &inst->targets[1], false, true,
                                rc_info.ret_type, rc_info.ret_types, rc_info.ret_count);
            break;
        }

        case PIR_OP_RESUME:
            if (v->mode == PIR_VERIFY_LIR) {
                pir_diag_error(v->diag, inst->src_line, 0u, "LIR forbids HIR-only 'resume'");
                break;
            }
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 1u);
            if (inst->operand_count == 1u) {
                check_operand_kind_and_type(v, fn, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR),
                                            inst->src_line, "resume");
            }
            break;

        case PIR_OP_RET: {
            check_result_count(v, inst, 0u);
            uint32_t expected_rc = pir_fn_ret_count(fn);
            check_op_count(v, inst, expected_rc);
            for (uint32_t r = 0u; r < expected_rc && r < inst->operand_count; ++r) {
                PirType exp_rt = pir_fn_ret_type(fn, r);
                if (!pir_type_eq(inst->operands[r].type, exp_rt)) {
                    char b1[64], b2[64];
                    pir_diag_error(v->diag, inst->src_line, 0u,
                                   "ret value %u type mismatch (expected %s, got %s)",
                                   r,
                                   type_str(v->mod, exp_rt, b1, sizeof(b1)),
                                   type_str(v->mod, inst->operands[r].type, b2, sizeof(b2)));
                } else {
                    check_operand_kind_and_type(v, fn, &inst->operands[r], exp_rt,
                                                inst->src_line, "ret");
                }
            }
            break;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            check_result_count(v, inst, 0u);
            check_op_count(v, inst, 0u);
            break;
    }
}

static bool has_file_id(const PirModule *mod, PirFileId fid) {
    for (uint32_t i = 0u; i < mod->files.len; ++i) {
        if (mod->files.data[i].id == fid) return true;
    }
    return false;
}

static void check_unreachable_operand(Verifier *v, const PirFunction *fn, PirBlockId b,
                                      uint32_t j, const uint32_t *inst_pos,
                                      const PirBlockId *inst_blk, const PirOperand *op,
                                      uint32_t line) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return;
    const PirValueDef *vd = &fn->values.data[op->u.val];
    if (vd->def_block == PIR_INVALID_ID) return;
    if (vd->def_block >= fn->blocks.len) {
        pir_diag_error(v->diag, line, 0u, "use of '%%%s' references invalid defining block", vd->name);
        return;
    }
    if (vd->def_inst != PIR_INVALID_ID) {
        if (vd->def_inst >= fn->insts.len || inst_pos[vd->def_inst] == PIR_INVALID_ID ||
            inst_blk[vd->def_inst] != vd->def_block) {
            pir_diag_error(v->diag, line, 0u,
                           "use of '%%%s' references deleted or detached instruction", vd->name);
            return;
        }
        if (vd->def_block == b && inst_pos[vd->def_inst] >= j) {
            pir_diag_error(v->diag, line, 0u,
                           "use of '%%%s' in '.%s' precedes its definition",
                           vd->name, fn->blocks.data[b].label);
        }
    }
}

static void verify_function(Verifier *v, const PirFunction *fn) {
    verify_params_and_ret(v, fn->name, fn->src_line, fn->cc, fn->attrs, fn->params,
                          fn->param_count, fn->is_variadic,
                          fn->ret_type, fn->ret_types, fn->ret_count, &fn->cabi_ret);
    if ((fn->attrs & PIR_FATTR_INLINE) != 0u && (fn->attrs & PIR_FATTR_NOINLINE) != 0u) {
        pir_diag_error(v->diag, fn->src_line, 0u,
                       "function '@%s' cannot have both 'inline' and 'noinline'", fn->name);
    }

    if (fn->linkage == PIR_LINK_EXTERN) {
        if ((fn->attrs & PIR_FATTR_NAKED) != 0u) {
            pir_diag_error(v->diag, fn->src_line, 0u, "extern function '@%s' cannot be naked", fn->name);
        }
        if (fn->section != NULL) {
            pir_diag_error(v->diag, fn->src_line, 0u, "extern function '@%s' cannot specify a section", fn->name);
        }
        if (fn->dbg_id != PIR_INVALID_ID) {
            pir_diag_error(v->diag, fn->src_line, 0u, "extern function '@%s' cannot have !dbg metadata", fn->name);
        }
        if (fn->is_defined) {
            pir_diag_error(v->diag, fn->src_line, 0u, "extern function '@%s' cannot have a body", fn->name);
        }
        return;
    }
    if ((fn->attrs & PIR_FATTR_NAKED) != 0u) {
        if (!fn->is_defined || fn->naked_asm == NULL || fn->blocks.len != 0u) {
            pir_diag_error(v->diag, fn->src_line, 0u,
                           "naked function '@%s' must define a single 'asm \"...\"' body with no blocks",
                           fn->name);
        }
        for (uint32_t i = 0u; i < fn->param_count; ++i) {
            if (fn->params[i].abi_kind != PIR_PARAM_NORMAL) {
                pir_diag_error(v->diag, fn->src_line, 0u,
                               "naked function '@%s' forbids HIR byval/retbuf parameters", fn->name);
                break;
            }
        }
        return;
    }
    if (!fn->is_defined || fn->blocks.len == 0u) {
        pir_diag_error(v->diag, fn->src_line, 0u, "function '@%s' must define at least one block", fn->name);
        return;
    }

    /* Validate all loc directives reference declared file IDs and valid debug scope/inlined_at. */
    for (uint32_t i = 1u; i < fn->locs.len; ++i) {
        const PirSourceLoc *sl = &fn->locs.data[i];
        if (!has_file_id(v->mod, sl->file_id)) {
            pir_diag_error(v->diag, fn->src_line, 0u,
                           "loc references undeclared file id %u", sl->file_id);
        }
        if (sl->scope_id != PIR_INVALID_ID) {
            bool ok_sc = false;
            if (sl->scope_id < v->mod->dbg_recs.len) {
                PirDbgKind k = v->mod->dbg_recs.data[sl->scope_id].kind;
                ok_sc = (k == PIR_DBG_CU || k == PIR_DBG_NAMESPACE ||
                         k == PIR_DBG_FUNC || k == PIR_DBG_SCOPE);
            }
            if (!ok_sc) {
                pir_diag_error(v->diag, fn->src_line, 0u,
                               "loc scope must reference dbg_cu, dbg_namespace, dbg_func, or dbg_scope");
            }
        }
        if (sl->inlined_at != PIR_INVALID_ID) {
            if (sl->inlined_at >= v->mod->dbg_recs.len ||
                v->mod->dbg_recs.data[sl->inlined_at].kind != PIR_DBG_LOC) {
                pir_diag_error(v->diag, fn->src_line, 0u,
                               "loc inlined_at must reference a dbg_loc record");
            }
        }
    }

    /* Entry block must have 0 block parameters (PIR.md §7.1 #3). */
    if (fn->blocks.data[0].params.len != 0u) {
        pir_diag_error(v->diag, fn->blocks.data[0].src_line, 0u,
                       "entry block '.%s' must not declare block parameters",
                       fn->blocks.data[0].label);
    }

    /* Check function parameter ValueDef consistency. */
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        PirValueId pv = fn->params[i].val_id;
        if (pv == PIR_INVALID_ID) continue;
        if (pv >= fn->values.len) {
            pir_diag_error(v->diag, fn->src_line, 0u,
                           "function '@%s' param %u references invalid value id", fn->name, i);
        } else {
            const PirValueDef *vd = &fn->values.data[pv];
            if ((vd->def_block != PIR_INVALID_ID && vd->def_block != 0u) ||
                vd->def_inst != PIR_INVALID_ID) {
                pir_diag_error(v->diag, fn->src_line, 0u,
                               "function '@%s' param %u has inconsistent def_block/def_inst",
                               fn->name, i);
            }
            if ((fn->params[i].name != NULL) != (vd->name != NULL) ||
                (fn->params[i].name != NULL && strcmp(fn->params[i].name, vd->name) != 0)) {
                pir_diag_error(v->diag, fn->src_line, 0u,
                               "function '@%s' param %u name '%%%s' mismatches value name '%%%s'",
                               fn->name, i,
                               fn->params[i].name ? fn->params[i].name : "?",
                               vd->name ? vd->name : "?");
            }
        }
    }

    /* Check block label uniqueness, params, terminators, and record instruction positions. */
    uint32_t   *inst_pos = (uint32_t *)malloc((fn->insts.len + 1u) * sizeof(uint32_t));
    PirBlockId *inst_blk = (PirBlockId *)malloc((fn->insts.len + 1u) * sizeof(PirBlockId));
    if (!inst_pos || !inst_blk) abort();
    for (uint32_t i = 0u; i <= fn->insts.len; ++i) {
        inst_pos[i] = PIR_INVALID_ID;
        inst_blk[i] = PIR_INVALID_ID;
    }
    PirSymSet blk_syms;
    memset(&blk_syms, 0, sizeof(blk_syms));
    if (fn->blocks.len > 16u) {
        pir_symset_init(&blk_syms, fn->blocks.len);
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->label) {
            if (blk_syms.cap > 0u) {
                if (!pir_symset_insert(&blk_syms, blk->label)) {
                    pir_diag_error(v->diag, blk->src_line, 0u,
                                   "duplicate block label '.%s' in function '@%s'",
                                   blk->label, fn->name);
                }
            } else {
                for (uint32_t pb = 0u; pb < b; ++pb) {
                    if (fn->blocks.data[pb].label &&
                        strcmp(blk->label, fn->blocks.data[pb].label) == 0) {
                        pir_diag_error(v->diag, blk->src_line, 0u,
                                       "duplicate block label '.%s' in function '@%s'",
                                       blk->label, fn->name);
                        break;
                    }
                }
            }
        }
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId bpv = blk->params.data[k];
            if (bpv >= fn->values.len) {
                pir_diag_error(v->diag, blk->src_line, 0u, "invalid block param value id");
            } else {
                const PirValueDef *vd = &fn->values.data[bpv];
                if (vd->def_block != b || vd->def_inst != PIR_INVALID_ID ||
                    vd->param_index != k) {
                    pir_diag_error(v->diag, blk->src_line, 0u,
                                   "block param '%%%s' in '.%s' has inconsistent def_block/def_inst/param_index",
                                   vd->name ? vd->name : "?", blk->label);
                }
                check_ssa_type(v, vd->type, blk->src_line, "block param");
            }
        }
        if (blk->insts.len == 0u) {
            pir_diag_error(v->diag, blk->src_line, 0u,
                           "block '.%s' does not end with a terminator", blk->label);
            continue;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (iid >= fn->insts.len) {
                pir_diag_error(v->diag, blk->src_line, 0u, "invalid instruction id %u", iid);
                continue;
            }
            if (inst_pos[iid] != PIR_INVALID_ID) {
                pir_diag_error(v->diag, blk->src_line, 0u,
                               "instruction id %u placed more than once in '@%s'", iid, fn->name);
                continue;
            }
            inst_pos[iid] = j;
            inst_blk[iid] = b;
            const PirInst *inst = &fn->insts.data[iid];
            uint32_t nres = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < nres; ++r) {
                PirValueId rv = pir_inst_result(inst, r);
                if (rv != PIR_INVALID_ID && rv < fn->values.len) {
                    const PirValueDef *vd = &fn->values.data[rv];
                    if (vd->def_block != b || vd->def_inst != iid) {
                        pir_diag_error(v->diag, inst->src_line, 0u,
                                       "instruction result '%%%s' in '.%s' has inconsistent def_block/def_inst",
                                       vd->name ? vd->name : "?", blk->label);
                    }
                }
            }
            bool is_term = pir_op_is_terminator(inst->op);
            if (j + 1u < blk->insts.len && is_term) {
                pir_diag_error(v->diag, inst->src_line, 0u,
                               "terminator appears in middle of block '.%s'", blk->label);
            } else if (j + 1u == blk->insts.len && !is_term) {
                pir_diag_error(v->diag, blk->src_line, 0u,
                               "block '.%s' does not end with a terminator", blk->label);
            }
            verify_inst(v, fn, inst);
        }
    }

    /* Build CFG & Dominators and verify strict SSA dominance. */
    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    if (cfg.preds[0].len != 0u) {
        pir_diag_error(v->diag, fn->blocks.data[0].src_line, 0u,
                       "entry block '.%s' cannot have predecessors", fn->blocks.data[0].label);
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (!cfg.reachable[b]) {
            /* Even in unreachable blocks, verify same-block def-before-use and valid defs. */
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j] >= fn->insts.len) continue;
                const PirInst *inst = &fn->insts.data[blk->insts.data[j]];
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    check_unreachable_operand(v, fn, b, j, inst_pos, inst_blk,
                                              &inst->operands[k], inst->src_line);
                }
                uint32_t nt = pir_inst_target_count(inst);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(inst, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        check_unreachable_operand(v, fn, b, j, inst_pos, inst_blk,
                                                  &bt->args[k], inst->src_line);
                    }
                }
            }
            continue;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j] >= fn->insts.len) continue;
            const PirInst *inst = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                check_dom_operand(v, fn, &dom, b, j, inst_pos, inst_blk, &inst->operands[k], inst->src_line);
            }
            uint32_t nt = pir_inst_target_count(inst);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(inst, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    check_dom_operand(v, fn, &dom, b, j, inst_pos, inst_blk,
                                      &bt->args[k], inst->src_line);
                }
            }
        }
    }

    /* Reject cross-block SSA instruction definition cycles in unreachable blocks. */
    if (fn->values.len > 0u) {
        bool has_unreach = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            if (!cfg.reachable[b]) { has_unreach = true; break; }
        }
        if (has_unreach) {
            uint8_t *vcol = (uint8_t *)calloc(fn->values.len, 1u);
            typedef struct { PirValueId vid; uint32_t op_i; } UFrame;
            PIR_VEC(UFrame) ustk = {0};
            if (!vcol) abort();
            for (uint32_t sv = 0u; sv < fn->values.len; ++sv) {
                if (vcol[sv] != 0u) continue;
                const PirValueDef *svd = &fn->values.data[sv];
                if (svd->def_block == PIR_INVALID_ID || svd->def_block >= fn->blocks.len ||
                    cfg.reachable[svd->def_block] || svd->def_inst == PIR_INVALID_ID ||
                    svd->def_inst >= fn->insts.len) {
                    vcol[sv] = 2u;
                    continue;
                }
                vcol[sv] = 1u;
                UFrame uf = { sv, 0u };
                PIR_VEC_PUSH(&ustk, uf);
                while (ustk.len > 0u) {
                    UFrame *top = &ustk.data[ustk.len - 1u];
                    const PirValueDef *tvd = &fn->values.data[top->vid];
                    const PirInst *tins = &fn->insts.data[tvd->def_inst];
                    PirValueId nxt = PIR_INVALID_ID;
                    while (top->op_i < tins->operand_count) {
                        const PirOperand *op = &tins->operands[top->op_i++];
                        if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
                            const PirValueDef *ovd = &fn->values.data[op->u.val];
                            if (ovd->def_block != PIR_INVALID_ID && ovd->def_block < fn->blocks.len &&
                                !cfg.reachable[ovd->def_block] && ovd->def_inst != PIR_INVALID_ID &&
                                ovd->def_inst < fn->insts.len) {
                                nxt = op->u.val;
                                break;
                            }
                        }
                    }
                    if (nxt != PIR_INVALID_ID) {
                        if (vcol[nxt] == 1u) {
                            pir_diag_error(v->diag, tins->src_line, 0u,
                                           "cyclic SSA definition involving '%%%s' in unreachable block",
                                           fn->values.data[nxt].name);
                            while (ustk.len > 0u) {
                                vcol[ustk.data[--ustk.len].vid] = 2u;
                            }
                            break;
                        }
                        if (vcol[nxt] == 0u) {
                            vcol[nxt] = 1u;
                            UFrame nf = { nxt, 0u };
                            PIR_VEC_PUSH(&ustk, nf);
                        }
                    } else {
                        vcol[top->vid] = 2u;
                        ustk.len--;
                    }
                }
            }
            PIR_VEC_FREE(&ustk);
            free(vcol);
        }
    }

    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    pir_symset_destroy(&blk_syms);
    free(inst_blk);
    free(inst_pos);
}

static void verify_scalar_global_item(Verifier *v, const PirGlobal *g, PirScalarType sk,
                                      const PirGlobalItem *gi) {
    if (sk == PIR_SCALAR_VALIST) {
        pir_diag_error(v->diag, g->src_line, 0u,
                       "va_list field is not allowed in global '@%s'", g->name);
        return;
    }
    PirGlobalItemKind ik = gi->kind;
    if (gi->item_scalar != PIR_SCALAR_VOID && gi->item_scalar != sk) {
        pir_diag_error(v->diag, g->src_line, 0u,
                       "typed global initializer prefix mismatches element type in global '@%s'",
                       g->name);
        return;
    }
    uint8_t ptr_bytes = v->target ? v->target->ptr_bytes : 8u;
    uint64_t scalar_sz = (v->target)
                         ? pir_type_layout(v->mod, v->target, pir_type_scalar(sk)).size
                         : (uint64_t)(pir_type_bits(pir_type_scalar(sk), ptr_bytes) / 8u);
    if (ik == PIR_GITEM_ZERO) {
        if (gi->len != 0u && gi->len != scalar_sz) {
            pir_diag_error(v->diag, g->src_line, 0u,
                           "zeroinit size %" PRIu64 " mismatches scalar size %" PRIu64 " in global '@%s'",
                           gi->len, scalar_sz, g->name);
        }
    } else if (ik == PIR_GITEM_BYTES) {
        pir_diag_error(v->diag, g->src_line, 0u,
                       "string initializer invalid for scalar global '@%s'", g->name);
    } else if (ik == PIR_GITEM_RELOC) {
        if (sk != PIR_SCALAR_PTR) {
            pir_diag_error(v->diag, g->src_line, 0u,
                           "relocation initializer invalid for non-ptr global '@%s'", g->name);
        }
    } else if (ik == PIR_GITEM_REL32) {
        pir_diag_error(v->diag, g->src_line, 0u,
                       "rel32 initializer is only valid in untyped data blocks (global '@%s')",
                       g->name);
    } else if (ik == PIR_GITEM_FLOAT) {
        if (!pir_scalar_is_float(sk)) {
            pir_diag_error(v->diag, g->src_line, 0u,
                           "float initializer invalid for non-float global '@%s'", g->name);
        } else if (sk == PIR_SCALAR_F32 && gi->f32_overflow) {
            pir_diag_error(v->diag, g->src_line, 0u,
                           "float literal overflows f32 range in global '@%s'", g->name);
        }
    } else if (ik == PIR_GITEM_INT) {
        if (sk == PIR_SCALAR_PTR) {
            if (gi->int_neg || gi->int_hi != 0u ||
                (ptr_bytes < 8u && gi->int_lo > pir_ptr_int_mask(ptr_bytes))) {
                pir_diag_error(v->diag, g->src_line, 0u,
                               "pointer integer address out of %u-bit range in global '@%s'",
                               (unsigned)ptr_bytes * 8u, g->name);
            }
        } else if (pir_scalar_is_float(sk)) {
            if (gi->int_hi != 0u) {
                pir_diag_error(v->diag, g->src_line, 0u,
                               "128-bit integer initializer invalid for float global '@%s'", g->name);
            }
        } else if (pir_scalar_is_int(sk)) {
            uint32_t bits = pir_type_bits(pir_type_scalar(sk), ptr_bytes);
            check_int_imm_range(v, bits, gi->int_lo, gi->int_hi, gi->int_neg, g->src_line, "global initializer");
        }
    }
}

static bool agg_contains_valist_rec(const PirModule *mod, PirType ty, int8_t *cache, uint32_t depth) {
    if (depth > 256u) return false;
    if (ty.kind == PIR_TYPE_SCALAR) return ty.u.scalar == PIR_SCALAR_VALIST;
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) return false;
    uint32_t aid = ty.u.agg_id;
    if (cache) {
        if (cache[aid] == 1) return true;
        if (cache[aid] == 0 || cache[aid] == 2) return false;
        cache[aid] = 2;
    }
    const PirAggDef *ad = &mod->agg_types.data[aid];
    bool res = false;
    switch (ad->kind) {
        case PIR_AGG_ARRAY:
            res = agg_contains_valist_rec(mod, ad->elem_type, cache, depth + 1u);
            break;
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT:
        case PIR_AGG_UNION:
        case PIR_AGG_LAYOUT:
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                if (agg_contains_valist_rec(mod, ad->fields[f], cache, depth + 1u)) {
                    res = true;
                    break;
                }
            }
            break;
    }
    if (cache) cache[aid] = res ? 1 : 0;
    return res;
}

typedef struct {
    Verifier        *v;
    const PirGlobal *g;
} VerifyAggCtx;

static void verify_agg_on_depth(void *ctx) {
    VerifyAggCtx *vc = (VerifyAggCtx *)ctx;
    pir_diag_error(vc->v->diag, vc->g->src_line, 0u,
                   "aggregate global '@%s' nesting exceeds maximum depth", vc->g->name);
}

static void verify_agg_on_zero(PirType ty, const PirGlobalItem *zi, uint64_t byte_size, void *ctx) {
    (void)byte_size;
    VerifyAggCtx *vc = (VerifyAggCtx *)ctx;
    if (zi->len != 0u && vc->v->target) {
        PirTypeLayout ly = pir_type_layout(vc->v->mod, vc->v->target, ty);
        if (!ly.overflow && zi->len != ly.size) {
            pir_diag_error(vc->v->diag, vc->g->src_line, 0u,
                           "zeroinit size %" PRIu64 " mismatches element size %" PRIu64 " in global '@%s'",
                           zi->len, ly.size, vc->g->name);
        }
    }
}

static void verify_agg_on_scalar(PirScalarType sc, const PirGlobalItem *it, uint64_t byte_size, void *ctx) {
    (void)byte_size;
    VerifyAggCtx *vc = (VerifyAggCtx *)ctx;
    verify_scalar_global_item(vc->v, vc->g, sc, it);
}

static void verify_agg_on_i8_string(uint64_t array_len, uint64_t byte_size,
                                    const PirGlobalItem *bi, void *ctx) {
    (void)byte_size;
    VerifyAggCtx *vc = (VerifyAggCtx *)ctx;
    if (bi->len > array_len) {
        pir_diag_error(vc->v->diag, vc->g->src_line, 0u,
                       "string initializer for '@%s' exceeds array length (%" PRIu64 " > %" PRIu64 ")",
                       vc->g->name, bi->len, array_len);
    }
}

static uint64_t verify_layout_field_min_size(const PirModule *mod, const PirTargetSpec *target,
                                             PirType ty, uint32_t depth) {
    if (depth > 256u) return 0u;
    if (target) {
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        return ly.overflow ? 0u : ly.size;
    }
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_VOID) return 0u;
        if (ty.u.scalar == PIR_SCALAR_PTR || ty.u.scalar == PIR_SCALAR_IPTR ||
            ty.u.scalar == PIR_SCALAR_VALIST) {
            return 2u;
        }
        return (uint64_t)(pir_scalar_bits(ty.u.scalar, 2u) / 8u);
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        return (uint64_t)(pir_vec_bits(ty.u.vec) / 8u);
    }
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) return 0u;
    const PirAggDef *ad = &mod->agg_types.data[ty.u.agg_id];
    switch (ad->kind) {
        case PIR_AGG_LAYOUT:
            return ad->explicit_size;
        case PIR_AGG_ARRAY: {
            if (ad->array_len == 0u) return 0u;
            uint64_t esz = verify_layout_field_min_size(mod, NULL, ad->elem_type, depth + 1u);
            if (esz == 0u) return 0u;
            return (esz > UINT64_MAX / ad->array_len) ? UINT64_MAX : (ad->array_len * esz);
        }
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT: {
            uint64_t sum = 0u;
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                uint64_t fsz = verify_layout_field_min_size(mod, NULL, ad->fields[f], depth + 1u);
                if (fsz > UINT64_MAX - sum) return UINT64_MAX;
                sum += fsz;
            }
            return sum;
        }
        case PIR_AGG_UNION: {
            uint64_t mx = 0u;
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                uint64_t fsz = verify_layout_field_min_size(mod, NULL, ad->fields[f], depth + 1u);
                if (fsz > mx) mx = fsz;
            }
            return mx;
        }
    }
    return 0u;
}

static bool agg_has_overlapping_layout_rec(const PirModule *mod, const PirTargetSpec *target,
                                           PirType ty, uint32_t depth,
                                           const char **out_layout_name) {
    if (depth > 256u || ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) {
        return false;
    }
    const PirAggDef *ad = &mod->agg_types.data[ty.u.agg_id];
    switch (ad->kind) {
        case PIR_AGG_ARRAY:
            return ad->array_len > 0u &&
                   agg_has_overlapping_layout_rec(mod, target, ad->elem_type, depth + 1u, out_layout_name);
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT:
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                if (agg_has_overlapping_layout_rec(mod, target, ad->fields[f], depth + 1u, out_layout_name)) {
                    return true;
                }
            }
            return false;
        case PIR_AGG_UNION:
            if (ad->field_count > 0u &&
                agg_has_overlapping_layout_rec(mod, target, ad->fields[0], depth + 1u, out_layout_name)) {
                return true;
            }
            return false;
        case PIR_AGG_LAYOUT: {
            for (uint32_t i = 0u; i < ad->field_count; ++i) {
                uint64_t off_i = ad->field_offsets ? ad->field_offsets[i] : 0u;
                uint64_t sz_i  = verify_layout_field_min_size(mod, target, ad->fields[i], depth + 1u);
                if (sz_i == 0u || sz_i > UINT64_MAX - off_i) continue;
                uint64_t end_i = off_i + sz_i;
                for (uint32_t j = i + 1u; j < ad->field_count; ++j) {
                    uint64_t off_j = ad->field_offsets ? ad->field_offsets[j] : 0u;
                    uint64_t sz_j  = verify_layout_field_min_size(mod, target, ad->fields[j], depth + 1u);
                    if (sz_j == 0u || sz_j > UINT64_MAX - off_j) continue;
                    uint64_t end_j = off_j + sz_j;
                    if (off_i < end_j && off_j < end_i) {
                        if (out_layout_name) *out_layout_name = ad->name ? ad->name : "anon";
                        return true;
                    }
                }
            }
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                if (agg_has_overlapping_layout_rec(mod, target, ad->fields[f], depth + 1u, out_layout_name)) {
                    return true;
                }
            }
            return false;
        }
    }
    return false;
}

static uint32_t verify_agg_global_items(Verifier *v, const PirGlobal *g, PirType ty, int8_t *pad_cache) {
    VerifyAggCtx vc = { v, g };
    PirAggInitVisitor vis = {
        false,
        verify_agg_on_depth,
        NULL,
        verify_agg_on_zero,
        verify_agg_on_scalar,
        verify_agg_on_i8_string,
        NULL
    };
    return pir_agg_init_walk(v->mod, v->target, ty, g->items, g->item_count, pad_cache, &vis, &vc);
}

static void check_unique_symbol(Verifier *v, const char *name, uint32_t line,
                                PirSymSet *seen) {
    if (!pir_symset_insert(seen, name)) {
        pir_diag_error(v->diag, line, 0u, "duplicate module symbol '@%s'", name);
    }
}

static void check_elf_symbol_name(Verifier *v, const char *name, PirLinkage linkage, uint32_t line) {
    if (!v->target || v->target->os == PIR_OS_MACOS || pir_os_is_coff(v->target->os) || !name) {
        return;
    }
    if (pir_sym_is_raw(name)) name++;
    if (strcmp(name, ".") == 0) {
        pir_diag_error(v->diag, line, 0u, "symbol name '.' is not representable on ELF targets");
    }
    if ((linkage == PIR_LINK_EXPORT || linkage == PIR_LINK_HIDDEN || linkage == PIR_LINK_WEAK) &&
        strncmp(name, ".L", 2u) == 0) {
        pir_diag_error(v->diag, line, 0u,
                       "exported/weak symbol '@%s' starting with '.L' is invalid on ELF targets", name);
    }
    if (strncmp(name, ".L__pir_", 8u) == 0) {
        pir_diag_error(v->diag, line, 0u,
                       "symbol '@%s' uses reserved ELF compiler label prefix '.L__pir_'", name);
    }
    if (pir_target_is_elf_reserved_sym(v->target, name) || pir_symset_contains(&v->elf_secs, name)) {
        pir_diag_error(v->diag, line, 0u,
                       "symbol '@%s' collides with ELF section name", name);
    }
}

static void check_section_name(Verifier *v, const char *sec, uint32_t line) {
    const char *err = pir_target_validate_section(v->target, sec);
    if (err) {
        pir_diag_error(v->diag, line, 0u, "%s ('%s')", err, sec);
    }
}

static bool is_nobits_section(const Verifier *v, const char *sec) {
    if (pir_target_section_is_nobits(v->target, sec)) return true;
    if (v->target && v->target->os == PIR_OS_MACOS && sec) {
        char key[40];
        if (pir_target_macho_seg_sec_key(sec, key, sizeof(key)) &&
            pir_symset_contains(&v->macho_zf_secs, key)) {
            return true;
        }
    }
    return false;
}

bool pir_verify_module(const PirModule *mod, PirVerifyMode mode,
                       const PirTargetSpec *target, PirDiag *diag) {
    PirTargetSpec parsed_target;
    if (!target) {
        if (mod->target_triple && pir_target_from_triple(mod->target_triple, &parsed_target)) {
            target = &parsed_target;
        }
    }

    Verifier v;
    memset(&v, 0, sizeof(v));
    v.mod    = mod;
    v.mode   = mode;
    v.target = target;
    v.diag   = diag;
    pir_symset_init(&v.ref_syms, mod->globals.len + mod->funcs.len + mod->aliases.len + 1u);
    pir_symset_init(&v.func_syms, mod->funcs.len + mod->aliases.len + 1u);
    pir_symmap_init(&v.glob_idx, mod->globals.len + mod->aliases.len + 1u);
    pir_symset_init(&v.elf_secs, 16u);
    pir_symset_init(&v.macho_zf_secs, 8u);
    PIR_VEC(char *) macho_zf_bufs = {0};
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        pir_symset_insert(&v.ref_syms, mod->aliases.data[i].name);
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (mod->globals.data[i].linkage != PIR_LINK_EXTERN) {
            pir_symmap_put_if_absent(&v.glob_idx, mod->globals.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        pir_symset_insert(&v.ref_syms, mod->globals.data[i].name);
        pir_symmap_put_if_absent(&v.glob_idx, mod->globals.data[i].name, i);
        if (mod->globals.data[i].seg == PIR_GSEG_TLS) {
            pir_symset_insert(&v.tls_syms, mod->globals.data[i].name);
        }
        if (mod->globals.data[i].section) {
            pir_symset_insert(&v.elf_secs, mod->globals.data[i].section);
            if (target && target->os == PIR_OS_MACOS &&
                pir_target_section_is_nobits(target, mod->globals.data[i].section)) {
                char key[40];
                if (pir_target_macho_seg_sec_key(mod->globals.data[i].section, key, sizeof(key))) {
                    size_t klen = strlen(key) + 1u;
                    char *kcopy = (char *)malloc(klen);
                    if (!kcopy) abort();
                    memcpy(kcopy, key, klen);
                    PIR_VEC_PUSH(&macho_zf_bufs, kcopy);
                    pir_symset_insert(&v.macho_zf_secs, kcopy);
                }
            }
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        pir_symset_insert(&v.ref_syms, mod->funcs.data[i].name);
        pir_symset_insert(&v.func_syms, mod->funcs.data[i].name);
        if (mod->funcs.data[i].section) {
            pir_symset_insert(&v.elf_secs, mod->funcs.data[i].section);
        }
    }
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const char *aname = mod->aliases.data[i].name;
        const char *atgt  = mod->aliases.data[i].target;
        if (!aname || !atgt) continue;
        if (pir_symset_contains(&v.tls_syms, atgt)) {
            pir_symset_insert(&v.tls_syms, aname);
        }
        if (pir_symset_contains(&v.func_syms, atgt)) {
            pir_symset_insert(&v.func_syms, aname);
        }
        uint32_t gid = 0u;
        if (pir_symmap_get(&v.glob_idx, atgt, &gid)) {
            pir_symmap_put_if_absent(&v.glob_idx, aname, gid);
        }
    }

    if (mod->target_triple && strcmp(mod->target_triple, "generic") != 0 && !target) {
        pir_diag_error(diag, 1u, 0u, "invalid or unsupported target triple '%s'",
                       mod->target_triple);
    } else if (mode == PIR_VERIFY_LIR && !target) {
        pir_diag_error(diag, 1u, 0u, "LIR verification requires a target triple");
    }

    /* Unique file IDs. */
    for (uint32_t i = 0u; i < mod->files.len; ++i) {
        for (uint32_t j = 0u; j < i; ++j) {
            if (mod->files.data[i].id == mod->files.data[j].id) {
                pir_diag_error(diag, 0u, 0u, "duplicate file id %u", mod->files.data[i].id);
                break;
            }
        }
    }

    /* Unique module-level @symbols across types, sigs, globals, funcs. */
    uint32_t max_syms = mod->agg_types.len + mod->sigs.len + mod->globals.len + mod->funcs.len + 1u;
    PirSymSet seen;
    pir_symset_init(&seen, max_syms);

    /* Aggregates. */
    uint8_t *agg_color   = (uint8_t *)calloc(mod->agg_types.len + 1u, 1u);
    bool    *agg_acyclic = (bool *)calloc(mod->agg_types.len + 1u, sizeof(bool));
    int8_t  *pad_cache   = (int8_t *)malloc(mod->agg_types.len + 1u);
    int8_t  *vl_cache    = (int8_t *)malloc(mod->agg_types.len + 1u);
    if (!agg_color || !agg_acyclic || !pad_cache || !vl_cache) abort();
    memset(pad_cache, -1, mod->agg_types.len + 1u);
    memset(vl_cache,  -1, mod->agg_types.len + 1u);
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        const PirAggDef *a = &mod->agg_types.data[i];
        if (a->name) {
            check_unique_symbol(&v, a->name, a->src_line, &seen);
        }
        if (mode == PIR_VERIFY_LIR) {
            pir_diag_error(diag, a->src_line, 0u,
                           "LIR forbids aggregate type declarations%s%s%s",
                           a->name ? " '@" : "", a->name ? a->name : "",
                           a->name ? "'" : "");
            continue;
        }
        if (a->kind == PIR_AGG_ARRAY) {
            if (a->elem_type.kind == PIR_TYPE_SCALAR && a->elem_type.u.scalar == PIR_SCALAR_VOID) {
                pir_diag_error(diag, a->src_line, 0u, "array element type cannot be void");
            } else if (a->elem_type.kind == PIR_TYPE_VECTOR && a->elem_type.u.vec == PIR_VEC_NONE) {
                pir_diag_error(diag, a->src_line, 0u, "array element type cannot be invalid vector");
            } else if (a->elem_type.kind == PIR_TYPE_NAMED_AGG &&
                       a->elem_type.u.agg_id >= mod->agg_types.len) {
                pir_diag_error(diag, a->src_line, 0u, "array element references unknown aggregate type");
            }
        } else {
            for (uint32_t f = 0u; f < a->field_count; ++f) {
                if (a->fields[f].kind == PIR_TYPE_SCALAR && a->fields[f].u.scalar == PIR_SCALAR_VOID) {
                    pir_diag_error(diag, a->src_line, 0u, "struct/union/layout field cannot have type void");
                } else if (a->fields[f].kind == PIR_TYPE_VECTOR && a->fields[f].u.vec == PIR_VEC_NONE) {
                    pir_diag_error(diag, a->src_line, 0u, "struct/union/layout field cannot have invalid vector type");
                } else if (a->fields[f].kind == PIR_TYPE_NAMED_AGG &&
                           a->fields[f].u.agg_id >= mod->agg_types.len) {
                    pir_diag_error(diag, a->src_line, 0u,
                                   "struct/union/layout field %u references unknown aggregate type", f);
                }
            }
        }
        if (a->kind == PIR_AGG_LAYOUT) {
            if (!align_valid_u32(a->min_align) || a->min_align > 4096u) {
                pir_diag_error(diag, a->src_line, 0u,
                               "layout type alignment %u is invalid", a->min_align);
            }
        } else if (a->min_align != 0u && (!align_valid_u32(a->min_align) || a->min_align > 4096u)) {
            pir_diag_error(diag, a->src_line, 0u,
                           "aggregate type alignment %u is invalid", a->min_align);
        }
        bool acyclic = check_agg_cycles(&v, i, agg_color);
        agg_acyclic[i] = acyclic;
        if (acyclic && target) {
            PirTypeLayout ly = pir_type_layout(mod, target, pir_type_agg(i));
            if (ly.overflow) {
                pir_diag_error(diag, a->src_line, 0u, "aggregate type '@%s' layout size overflow",
                               a->name ? a->name : "anon");
            } else if (a->kind == PIR_AGG_LAYOUT) {
                for (uint32_t f = 0u; f < a->field_count; ++f) {
                    PirTypeLayout fl = pir_type_layout(mod, target, a->fields[f]);
                    uint64_t foff = a->field_offsets ? a->field_offsets[f] : 0u;
                    if (fl.overflow || foff > a->explicit_size || fl.size > a->explicit_size - foff) {
                        pir_diag_error(diag, a->src_line, 0u,
                                       "layout '@%s' field %u at @%" PRIu64 " (size %" PRIu64 ") exceeds layout size %" PRIu64,
                                       a->name ? a->name : "anon", f, foff, fl.size, a->explicit_size);
                    }
                }
            }
        }
    }
    free(agg_color);

    /* Signatures. */
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        const PirSigDef *s = &mod->sigs.data[i];
        check_unique_symbol(&v, s->name, s->src_line, &seen);
        if ((s->attrs & PIR_FATTR_NAKED) != 0u) {
            pir_diag_error(diag, s->src_line, 0u, "signature '@%s' cannot be naked", s->name);
        }
        if ((s->attrs & PIR_FATTR_INLINE) != 0u && (s->attrs & PIR_FATTR_NOINLINE) != 0u) {
            pir_diag_error(diag, s->src_line, 0u,
                           "signature '@%s' cannot have both 'inline' and 'noinline'", s->name);
        }
        verify_params_and_ret(&v, s->name, s->src_line, s->cc, s->attrs, s->params,
                              s->param_count, s->is_variadic,
                              s->ret_type, s->ret_types, s->ret_count, &s->cabi_ret);
    }

    /* Globals. */
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        check_unique_symbol(&v, g->name, g->src_line, &seen);
        check_elf_symbol_name(&v, g->name, g->linkage, g->src_line);
        check_section_name(&v, g->section, g->src_line);
        if (g->align != 0u && !align_valid_u32(g->align)) {
            pir_diag_error(diag, g->src_line, 0u,
                           "alignment %u is not a valid power of two", g->align);
        }
        if (g->linkage == PIR_LINK_EXTERN) {
            if (g->item_count > 0u || g->is_zeroinit || g->is_braced) {
                pir_diag_error(diag, g->src_line, 0u, "extern global '@%s' cannot have an initializer", g->name);
            }
            if (g->section != NULL) {
                pir_diag_error(diag, g->src_line, 0u, "extern global '@%s' cannot specify a section", g->name);
            }
            if (g->dbg_id != PIR_INVALID_ID) {
                pir_diag_error(diag, g->src_line, 0u, "extern global '@%s' cannot have !dbg metadata", g->name);
            }
        } else {
            if (!g->is_zeroinit && g->item_count == 0u) {
                bool allow_empty_zst = (g->has_type &&
                                        g->type.kind == PIR_TYPE_NAMED_AGG &&
                                        g->type.u.agg_id < mod->agg_types.len &&
                                        agg_acyclic[g->type.u.agg_id] &&
                                        pir_agg_is_pad_only_cached(mod, g->type, pad_cache));
                if (!allow_empty_zst) {
                    pir_diag_error(diag, g->src_line, 0u, "global '@%s' requires an initializer", g->name);
                }
            }
            if (is_nobits_section(&v, g->section) && !pir_global_is_all_zero(g)) {
                pir_diag_error(diag, g->src_line, 0u,
                               "global '@%s' in nobits/zerofill section '%s' cannot have non-zero initializer",
                               g->name, g->section);
            }
        }
        if (g->has_type) {
            if (g->type.kind == PIR_TYPE_SCALAR && g->type.u.scalar == PIR_SCALAR_VOID) {
                pir_diag_error(diag, g->src_line, 0u, "global '@%s' cannot have type void", g->name);
            }
            if (g->type.kind == PIR_TYPE_SCALAR && g->type.u.scalar == PIR_SCALAR_VALIST) {
                pir_diag_error(diag, g->src_line, 0u, "global '@%s' cannot have type va_list", g->name);
            }
            if (g->type.kind == PIR_TYPE_VECTOR && g->type.u.vec == PIR_VEC_NONE) {
                pir_diag_error(diag, g->src_line, 0u, "global '@%s' cannot have invalid vector type", g->name);
            }
            if (g->type.kind == PIR_TYPE_SCALAR && g->item_count > 0u) {
                if (g->item_count != 1u) {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "scalar global '@%s' expects 1 initializer item, got %u",
                                   g->name, g->item_count);
                } else {
                    verify_scalar_global_item(&v, g, g->type.u.scalar, &g->items[0]);
                }
            } else if (g->type.kind == PIR_TYPE_VECTOR && !g->is_zeroinit && g->item_count > 0u) {
                uint32_t lanes = pir_vec_lanes(g->type.u.vec);
                PirScalarType elem = pir_vec_elem_scalar(g->type.u.vec);
                uint64_t vec_bytes = (uint64_t)(pir_vec_bits(g->type.u.vec) / 8u);
                bool single_zero = (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO);
                if (single_zero) {
                    if (g->items[0].len != 0u && g->items[0].len != vec_bytes) {
                        pir_diag_error(diag, g->src_line, 0u,
                                       "zeroinit size %" PRIu64 " mismatches vector size %" PRIu64 " in '@%s'",
                                       g->items[0].len, vec_bytes, g->name);
                    }
                } else {
                    if (g->item_count != lanes) {
                        pir_diag_error(diag, g->src_line, 0u,
                                       "vector global '@%s' expects %u lane initializers, got %u",
                                       g->name, lanes, g->item_count);
                    }
                    for (uint32_t k = 0u; k < g->item_count; ++k) {
                        PirGlobalItemKind ik = g->items[k].kind;
                        if (ik == PIR_GITEM_ZERO) {
                            pir_diag_error(diag, g->src_line, 0u,
                                           "zeroinit cannot be mixed in vector lane list for '@%s'", g->name);
                        } else {
                            verify_scalar_global_item(&v, g, elem, &g->items[k]);
                        }
                    }
                }
            } else if (g->type.kind == PIR_TYPE_NAMED_AGG && g->type.u.agg_id >= mod->agg_types.len) {
                pir_diag_error(diag, g->src_line, 0u,
                               "global '@%s' references unknown aggregate type", g->name);
            } else if (g->type.kind == PIR_TYPE_NAMED_AGG && g->type.u.agg_id < mod->agg_types.len) {
                if (agg_acyclic[g->type.u.agg_id] &&
                    agg_contains_valist_rec(mod, g->type, vl_cache, 0u)) {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "global '@%s' aggregate type cannot contain va_list", g->name);
                }
                if (!g->is_zeroinit && g->item_count > 0u && agg_acyclic[g->type.u.agg_id]) {
                    if (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO) {
                        if (g->items[0].len != 0u && target) {
                            PirTypeLayout ly = pir_type_layout(mod, target, g->type);
                            if (!ly.overflow && g->items[0].len != ly.size) {
                                pir_diag_error(diag, g->src_line, 0u,
                                               "zeroinit size %" PRIu64 " mismatches aggregate size %" PRIu64 " in global '@%s'",
                                               g->items[0].len, ly.size, g->name);
                            }
                        }
                    } else {
                        const char *ov_name = NULL;
                        if (agg_has_overlapping_layout_rec(mod, target, g->type, 0u, &ov_name)) {
                            pir_diag_error(diag, g->src_line, 0u,
                                           "aggregate global '@%s' has non-zero initializer for layout '@%s' with overlapping fields (use .zero or untyped data)",
                                           g->name, ov_name ? ov_name : "anon");
                        }
                        uint32_t idx = verify_agg_global_items(&v, g, g->type, pad_cache);
                        if (idx < g->item_count) {
                            pir_diag_error(diag, g->src_line, 0u,
                                           "aggregate global '@%s' has too many initializer items (%u > %u)",
                                           g->name, g->item_count, idx);
                        }
                    }
                }
            }
            check_lir_type(&v, g->type, g->src_line, "global");
        } else if (g->is_zeroinit && g->item_count == 1u &&
                   g->items[0].kind == PIR_GITEM_ZERO) {
            if (g->items[0].len == 0u) {
                pir_diag_error(diag, g->src_line, 0u, "flattened zeroinit global '@%s' must have size > 0", g->name);
            } else if (g->items[0].len > max_obj_bytes(target)) {
                pir_diag_error(diag, g->src_line, 0u, "flattened zeroinit global '@%s' size %" PRIu64 " exceeds maximum",
                               g->name, g->items[0].len);
            }
        } else if (g->is_zeroinit && g->item_count == 0u) {
            pir_diag_error(diag, g->src_line, 0u,
                           "untyped global '@%s' with .zero requires positive byte count", g->name);
        } else if (g->item_count > 0u) {
            uint64_t total_bytes = 0u;
            uint64_t max_sz = max_obj_bytes(target);
            uint8_t ptr_b = target ? target->ptr_bytes : 8u;
            for (uint32_t k = 0u; k < g->item_count; ++k) {
                const PirGlobalItem *gi = &g->items[k];
                PirGlobalItemKind ik = gi->kind;
                uint64_t item_sz = 0u;
                if (ik == PIR_GITEM_INT) {
                    if (gi->item_scalar != PIR_SCALAR_VOID) {
                        verify_scalar_global_item(&v, g, gi->item_scalar, gi);
                        check_lir_type(&v, pir_type_scalar(gi->item_scalar), g->src_line, "global item");
                        item_sz = pir_scalar_bits(gi->item_scalar, ptr_b) / 8u;
                    } else {
                        if (gi->int_hi != 0u || (gi->int_neg ? gi->int_lo > 128u : gi->int_lo > 255u)) {
                            pir_diag_error(diag, g->src_line, 0u,
                                           "integer byte item in untyped global '@%s' out of 8-bit range",
                                           g->name);
                        }
                        item_sz = 1u;
                    }
                } else if (ik == PIR_GITEM_FLOAT && gi->item_scalar != PIR_SCALAR_VOID) {
                    verify_scalar_global_item(&v, g, gi->item_scalar, gi);
                    check_lir_type(&v, pir_type_scalar(gi->item_scalar), g->src_line, "global item");
                    item_sz = pir_scalar_bits(gi->item_scalar, ptr_b) / 8u;
                } else if (ik == PIR_GITEM_BYTES) {
                    item_sz = gi->len;
                } else if (ik == PIR_GITEM_RELOC) {
                    item_sz = ptr_b;
                } else if (ik == PIR_GITEM_REL32) {
                    item_sz = 4u;
                } else if (ik == PIR_GITEM_ZERO) {
                    if (gi->len == 0u) {
                        pir_diag_error(diag, g->src_line, 0u,
                                       "zeroinit item in untyped global '@%s' must have positive byte count", g->name);
                    }
                    item_sz = gi->len;
                } else {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "untyped braced global '@%s' only allows strings, typed scalars, byte ints, zeroinit N, ptr relocations, or rel32",
                                   g->name);
                }
                if (item_sz > max_sz || total_bytes > max_sz - item_sz) {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "untyped global '@%s' byte size exceeds maximum", g->name);
                    break;
                }
                total_bytes += item_sz;
            }
        }
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            if (g->items[k].kind == PIR_GITEM_RELOC || g->items[k].kind == PIR_GITEM_REL32) {
                const char *rname = g->items[k].sym_name;
                if (!has_symbol(&v, rname)) {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "global '@%s' references undefined symbol '@%s'",
                                   g->name, rname);
                } else if (pir_symset_contains(&v.tls_syms, rname)) {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "global '@%s' cannot take static address of tls global '@%s'",
                                   g->name, rname);
                } else if (g->items[k].kind == PIR_GITEM_RELOC &&
                           v.target && v.target->forbids_func_reloc_offset && g->items[k].sym_offset != 0 &&
                           pir_symset_contains(&v.func_syms, rname)) {
                    pir_diag_error(diag, g->src_line, 0u,
                                   "global '@%s': target forbids nonzero offset on function pointer relocation '@%s'",
                                   g->name, rname);
                }
                if (g->items[k].kind == PIR_GITEM_REL32) {
                    const char *bname = g->items[k].rel_base;
                    if (!has_symbol(&v, bname)) {
                        pir_diag_error(diag, g->src_line, 0u,
                                       "global '@%s' rel32 base references undefined symbol '@%s'",
                                       g->name, bname);
                    } else if (pir_symset_contains(&v.tls_syms, bname)) {
                        pir_diag_error(diag, g->src_line, 0u,
                                       "global '@%s' rel32 base cannot reference tls global '@%s'",
                                       g->name, bname);
                    }
                }
            }
        }
        if (g->dbg_id != PIR_INVALID_ID) {
            if (g->dbg_id >= mod->dbg_recs.len || mod->dbg_recs.data[g->dbg_id].kind != PIR_DBG_GLOBAL) {
                pir_diag_error(diag, g->src_line, 0u,
                               "global '@%s' !dbg attachment must reference a dbg_global record", g->name);
            }
        }
    }

    /* Validate all module-level debug records (PIR.md §7.1). */
    PirSymSet dbg_names;
    pir_symset_init(&dbg_names, mod->dbg_recs.len > 16u ? mod->dbg_recs.len : 16u);
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        if (r->id_name && !pir_symset_insert(&dbg_names, r->id_name)) {
            pir_diag_error(diag, r->src_line, 0u,
                           "duplicate debug record '!%s'", r->id_name);
        }
        if (r->kind == PIR_DBG_NONE) {
            pir_diag_error(diag, r->src_line, 0u,
                           "undefined debug metadata reference '!%s'", r->id_name ? r->id_name : "?");
            continue;
        }
        switch (r->kind) {
            case PIR_DBG_NONE:
            case PIR_DBG_CU:
            case PIR_DBG_BASE:
                break;
            case PIR_DBG_NAMESPACE: {
                if (r->u.ns.parent >= mod->dbg_recs.len ||
                    (mod->dbg_recs.data[r->u.ns.parent].kind != PIR_DBG_CU &&
                     mod->dbg_recs.data[r->u.ns.parent].kind != PIR_DBG_NAMESPACE)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_namespace '!%s' invalid parent scope", r->id_name);
                } else {
                    PirDbgId cur = r->u.ns.parent;
                    uint32_t hops = 0u;
                    while (cur < mod->dbg_recs.len && mod->dbg_recs.data[cur].kind == PIR_DBG_NAMESPACE) {
                        if (++hops > mod->dbg_recs.len) {
                            pir_diag_error(diag, r->src_line, 0u,
                                           "dbg_namespace '!%s' has cyclic parent chain", r->id_name);
                            break;
                        }
                        cur = mod->dbg_recs.data[cur].u.ns.parent;
                    }
                }
                if (!has_file_id(mod, r->u.ns.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_namespace '!%s' undeclared file id %u", r->id_name, r->u.ns.file);
                }
                break;
            }
            case PIR_DBG_FUNC: {
                PirDbgKind sk = (r->u.func.scope < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.func.scope].kind : PIR_DBG_NONE;
                if (sk != PIR_DBG_CU && sk != PIR_DBG_NAMESPACE && sk != PIR_DBG_FUNC && sk != PIR_DBG_SCOPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_func '!%s' invalid scope", r->id_name);
                } else {
                    PirDbgId cur = r->u.func.scope;
                    uint32_t hops = 0u;
                    while (cur < mod->dbg_recs.len) {
                        PirDbgKind ck = mod->dbg_recs.data[cur].kind;
                        if (ck != PIR_DBG_SCOPE && ck != PIR_DBG_NAMESPACE && ck != PIR_DBG_FUNC) break;
                        if (++hops > mod->dbg_recs.len) {
                            pir_diag_error(diag, r->src_line, 0u,
                                           "dbg_func '!%s' has cyclic scope chain", r->id_name);
                            break;
                        }
                        cur = (ck == PIR_DBG_SCOPE) ? mod->dbg_recs.data[cur].u.scope.parent
                            : (ck == PIR_DBG_NAMESPACE) ? mod->dbg_recs.data[cur].u.ns.parent
                            : mod->dbg_recs.data[cur].u.func.scope;
                    }
                }
                if (r->u.func.type_id >= mod->dbg_recs.len || mod->dbg_recs.data[r->u.func.type_id].kind != PIR_DBG_FUNC_TYPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_func '!%s' type must reference dbg_func_type", r->id_name);
                }
                if (!has_file_id(mod, r->u.func.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_func '!%s' undeclared file id %u", r->id_name, r->u.func.file);
                }
                break;
            }
            case PIR_DBG_SCOPE: {
                PirDbgKind pk = (r->u.scope.parent < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.scope.parent].kind : PIR_DBG_NONE;
                if (pk != PIR_DBG_CU && pk != PIR_DBG_NAMESPACE && pk != PIR_DBG_FUNC && pk != PIR_DBG_SCOPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_scope '!%s' invalid parent scope", r->id_name);
                } else {
                    PirDbgId cur = r->u.scope.parent;
                    uint32_t hops = 0u;
                    while (cur < mod->dbg_recs.len) {
                        PirDbgKind ck = mod->dbg_recs.data[cur].kind;
                        if (ck != PIR_DBG_SCOPE && ck != PIR_DBG_NAMESPACE && ck != PIR_DBG_FUNC) break;
                        if (++hops > mod->dbg_recs.len) {
                            pir_diag_error(diag, r->src_line, 0u,
                                           "dbg_scope '!%s' has cyclic parent chain", r->id_name);
                            break;
                        }
                        cur = (ck == PIR_DBG_SCOPE) ? mod->dbg_recs.data[cur].u.scope.parent
                            : (ck == PIR_DBG_NAMESPACE) ? mod->dbg_recs.data[cur].u.ns.parent
                            : mod->dbg_recs.data[cur].u.func.scope;
                    }
                }
                if (!has_file_id(mod, r->u.scope.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_scope '!%s' undeclared file id %u", r->id_name, r->u.scope.file);
                }
                break;
            }
            case PIR_DBG_LOC: {
                PirDbgKind sk = (r->u.loc.scope < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.loc.scope].kind : PIR_DBG_NONE;
                if (sk != PIR_DBG_CU && sk != PIR_DBG_NAMESPACE && sk != PIR_DBG_FUNC && sk != PIR_DBG_SCOPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_loc '!%s' invalid scope", r->id_name);
                }
                if (!has_file_id(mod, r->u.loc.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_loc '!%s' undeclared file id %u", r->id_name, r->u.loc.file);
                }
                /* Verify acyclic inlined_at chain. */
                PirDbgId cur = r->u.loc.inlined_at;
                uint32_t hops = 0u;
                while (cur != PIR_INVALID_ID) {
                    if (cur >= mod->dbg_recs.len || mod->dbg_recs.data[cur].kind != PIR_DBG_LOC) {
                        pir_diag_error(diag, r->src_line, 0u, "dbg_loc '!%s' inlined_at must reference dbg_loc", r->id_name);
                        break;
                    }
                    if (++hops > mod->dbg_recs.len) {
                        pir_diag_error(diag, r->src_line, 0u, "dbg_loc '!%s' has cyclic inlined_at chain", r->id_name);
                        break;
                    }
                    cur = mod->dbg_recs.data[cur].u.loc.inlined_at;
                }
                break;
            }
            case PIR_DBG_DERIVED:
                if (r->u.derived.base != PIR_INVALID_ID) {
                    PirDbgKind bk = (r->u.derived.base < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.derived.base].kind : PIR_DBG_NONE;
                    if (bk < PIR_DBG_BASE || bk > PIR_DBG_FUNC_TYPE) {
                        pir_diag_error(diag, r->src_line, 0u, "dbg_derived '!%s' base must be a debug type", r->id_name);
                    } else {
                        PirDbgId cur = r->u.derived.base;
                        uint32_t hops = 0u;
                        while (cur != PIR_INVALID_ID && cur < mod->dbg_recs.len &&
                               mod->dbg_recs.data[cur].kind == PIR_DBG_DERIVED) {
                            if (++hops > mod->dbg_recs.len) {
                                pir_diag_error(diag, r->src_line, 0u,
                                               "dbg_derived '!%s' has cyclic base chain", r->id_name);
                                break;
                            }
                            cur = mod->dbg_recs.data[cur].u.derived.base;
                        }
                    }
                }
                break;
            case PIR_DBG_ARRAY: {
                PirDbgKind ek = (r->u.array.elem < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.array.elem].kind : PIR_DBG_NONE;
                if (ek < PIR_DBG_BASE || ek > PIR_DBG_FUNC_TYPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_array '!%s' elem must be a debug type", r->id_name);
                }
                break;
            }
            case PIR_DBG_COMPOSITE:
                if (!has_file_id(mod, r->u.composite.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_composite '!%s' undeclared file id %u", r->id_name, r->u.composite.file);
                }
                for (uint32_t m = 0u; m < r->u.composite.member_count; ++m) {
                    PirDbgId mt = r->u.composite.members[m].type_id;
                    PirDbgKind mk = (mt < mod->dbg_recs.len) ? mod->dbg_recs.data[mt].kind : PIR_DBG_NONE;
                    if (mk < PIR_DBG_BASE || mk > PIR_DBG_FUNC_TYPE) {
                        pir_diag_error(diag, r->src_line, 0u, "dbg_composite '!%s' member type must be a debug type", r->id_name);
                    }
                }
                break;
            case PIR_DBG_ENUM: {
                if (!has_file_id(mod, r->u.en.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_enum '!%s' undeclared file id %u", r->id_name, r->u.en.file);
                }
                PirDbgKind bk = (r->u.en.base < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.en.base].kind : PIR_DBG_NONE;
                if (bk < PIR_DBG_BASE || bk > PIR_DBG_FUNC_TYPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_enum '!%s' base must be a debug type", r->id_name);
                }
                for (uint32_t vi = 0u; vi < r->u.en.variant_count; ++vi) {
                    if (r->u.en.variants[vi].is_tagged) {
                        PirDbgId vt = r->u.en.variants[vi].type_id;
                        PirDbgKind vk = (vt < mod->dbg_recs.len) ? mod->dbg_recs.data[vt].kind : PIR_DBG_NONE;
                        if (vk < PIR_DBG_BASE || vk > PIR_DBG_FUNC_TYPE) {
                            pir_diag_error(diag, r->src_line, 0u, "dbg_enum '!%s' variant type must be a debug type", r->id_name);
                        }
                    }
                }
                break;
            }
            case PIR_DBG_SUBRANGE: {
                PirDbgKind bk = (r->u.subrange.base < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.subrange.base].kind : PIR_DBG_NONE;
                if (bk < PIR_DBG_BASE || bk > PIR_DBG_FUNC_TYPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_subrange '!%s' base must be a debug type", r->id_name);
                }
                break;
            }
            case PIR_DBG_FUNC_TYPE:
                if (r->u.func_type.ret != PIR_INVALID_ID) {
                    PirDbgKind rk = (r->u.func_type.ret < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.func_type.ret].kind : PIR_DBG_NONE;
                    if (rk < PIR_DBG_BASE || rk > PIR_DBG_FUNC_TYPE) {
                        pir_diag_error(diag, r->src_line, 0u, "dbg_func_type '!%s' ret must be a debug type", r->id_name);
                    }
                }
                for (uint32_t pi = 0u; pi < r->u.func_type.param_count; ++pi) {
                    PirDbgId pt = r->u.func_type.params[pi];
                    PirDbgKind pk = (pt < mod->dbg_recs.len) ? mod->dbg_recs.data[pt].kind : PIR_DBG_NONE;
                    if (pk < PIR_DBG_BASE || pk > PIR_DBG_FUNC_TYPE) {
                        pir_diag_error(diag, r->src_line, 0u, "dbg_func_type '!%s' param must be a debug type", r->id_name);
                    }
                }
                break;
            case PIR_DBG_GLOBAL: {
                PirDbgKind tk = (r->u.global.type_id < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.global.type_id].kind : PIR_DBG_NONE;
                PirDbgKind sk = (r->u.global.scope < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.global.scope].kind : PIR_DBG_NONE;
                if (tk < PIR_DBG_BASE || tk > PIR_DBG_FUNC_TYPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_global '!%s' type must be a debug type", r->id_name);
                }
                if (sk != PIR_DBG_CU && sk != PIR_DBG_NAMESPACE && sk != PIR_DBG_FUNC && sk != PIR_DBG_SCOPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_global '!%s' invalid scope", r->id_name);
                }
                if (!has_file_id(mod, r->u.global.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_global '!%s' undeclared file id %u", r->id_name, r->u.global.file);
                }
                break;
            }
            case PIR_DBG_VAR: {
                PirDbgKind tk = (r->u.var.type_id < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.var.type_id].kind : PIR_DBG_NONE;
                PirDbgKind sk = (r->u.var.scope < mod->dbg_recs.len) ? mod->dbg_recs.data[r->u.var.scope].kind : PIR_DBG_NONE;
                if (tk < PIR_DBG_BASE || tk > PIR_DBG_FUNC_TYPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_var '!%s' type must be a debug type", r->id_name);
                }
                if (sk != PIR_DBG_CU && sk != PIR_DBG_NAMESPACE && sk != PIR_DBG_FUNC && sk != PIR_DBG_SCOPE) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_var '!%s' invalid scope", r->id_name);
                }
                if (!has_file_id(mod, r->u.var.file)) {
                    pir_diag_error(diag, r->src_line, 0u, "dbg_var '!%s' undeclared file id %u", r->id_name, r->u.var.file);
                }
                break;
            }
        }
    }
    pir_symset_destroy(&dbg_names);

    /* Aliases: unique name, non-extern linkage, target must be a defined symbol in this module. */
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const PirAlias *al = &mod->aliases.data[i];
        check_unique_symbol(&v, al->name, al->src_line, &seen);
        check_elf_symbol_name(&v, al->name, al->linkage, al->src_line);
        if (al->linkage == PIR_LINK_EXTERN) {
            pir_diag_error(diag, al->src_line, 0u, "alias '@%s' cannot have extern linkage", al->name);
        }
        bool found_def = false;
        for (uint32_t fi = 0u; fi < mod->funcs.len && !found_def; ++fi) {
            if (mod->funcs.data[fi].is_defined && strcmp(mod->funcs.data[fi].name, al->target) == 0) {
                found_def = true;
            }
        }
        for (uint32_t gi = 0u; gi < mod->globals.len && !found_def; ++gi) {
            if (mod->globals.data[gi].linkage != PIR_LINK_EXTERN &&
                strcmp(mod->globals.data[gi].name, al->target) == 0) {
                found_def = true;
            }
        }
        if (!found_def) {
            pir_diag_error(diag, al->src_line, 0u,
                           "alias '@%s' target '@%s' must be a defined function or global in the same module",
                           al->name, al->target);
        }
    }

    free(vl_cache);
    free(pad_cache);
    free(agg_acyclic);

    /* Functions. */
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *fn = &mod->funcs.data[i];
        check_unique_symbol(&v, fn->name, fn->src_line, &seen);
        check_elf_symbol_name(&v, fn->name, fn->linkage, fn->src_line);
        check_section_name(&v, fn->section, fn->src_line);
        if (is_nobits_section(&v, fn->section)) {
            pir_diag_error(diag, fn->src_line, 0u,
                           "function '@%s' cannot be placed in nobits/zerofill section '%s'",
                           fn->name, fn->section);
        }
        if (fn->dbg_id != PIR_INVALID_ID) {
            if (fn->dbg_id >= mod->dbg_recs.len || mod->dbg_recs.data[fn->dbg_id].kind != PIR_DBG_FUNC) {
                pir_diag_error(diag, fn->src_line, 0u,
                               "function '@%s' !dbg attachment must reference a dbg_func record", fn->name);
            }
        }
        verify_function(&v, fn);
    }

    pir_symset_destroy(&seen);
    pir_symset_destroy(&v.macho_zf_secs);
    for (uint32_t i = 0u; i < macho_zf_bufs.len; ++i) {
        free(macho_zf_bufs.data[i]);
    }
    PIR_VEC_FREE(&macho_zf_bufs);
    pir_symset_destroy(&v.elf_secs);
    pir_symmap_destroy(&v.glob_idx);
    pir_symset_destroy(&v.func_syms);
    pir_symset_destroy(&v.tls_syms);
    pir_symset_destroy(&v.ref_syms);
    return !pir_diag_has_errors(diag);
}
