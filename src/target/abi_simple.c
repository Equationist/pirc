/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Table-driven C ABI classifier for stack-based & simple GP-only targets:
 *   - i386 (SysV cdecl): 0 GP regs, inline 4B-aligned stack byval, sret on stack
 *   - m68k (SysV cdecl): 0 GP regs, inline 4B-aligned stack byval, indirect i128/vec
 *   - sparc32 (SysV v8): 6 x 32-bit GP regs (%o0..%o5), pointer byval, [%sp+64] sret
 *   - 16-bit MCUs (MSP430/PIC18/PIC16/8051/Z80/STM8/65xx/8086/PIC24):
 *     4 x 16-bit GP regs, inline 2B-aligned stack byval, sret in GP0
 */

#include "target/abi.h"
#include "lower/lower.h"

typedef struct {
    uint8_t max_gp;
    uint8_t word_bytes;
    uint8_t byval_fixed_align; /* 0 -> indirect caller-copy ptr; >0 -> inline stack byval align */
    bool    clamp_byval_align; /* i386: clamp ly.align to [1, byval_fixed_align] (0 -> default) */
    bool    check_pad_only;    /* i386: treat pad-only aggregate as empty */
    bool    i128_vec_indirect; /* m68k/sparc32/mcu16: i128 & vectors pass indirectly */
    uint8_t sret_gp_used;      /* GP arg regs consumed by hidden sret pointer */
} SimpleAbiDesc;

static const SimpleAbiDesc *simple_abi_desc(const PirTargetSpec *target) {
    static const SimpleAbiDesc DESC_I386    = { 0u, 4u, 4u, true,  true,  false, 0u };
    static const SimpleAbiDesc DESC_M68K    = { 0u, 4u, 4u, false, false, true,  0u };
    static const SimpleAbiDesc DESC_SPARC32 = { 6u, 4u, 0u, false, false, true,  0u };
    static const SimpleAbiDesc DESC_MCU16   = { 4u, 2u, 2u, false, false, true,  1u };

    if (target->arch == PIR_ARCH_I386)    return &DESC_I386;
    if (target->arch == PIR_ARCH_M68K)    return &DESC_M68K;
    if (target->arch == PIR_ARCH_SPARC32) return &DESC_SPARC32;
    return &DESC_MCU16;
}

bool pir_abi_simple_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    const SimpleAbiDesc *d = simple_abi_desc(target);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || (d->check_pad_only && pir_agg_is_pad_only(mod, pd->abi_type))) {
            pir_abi_set_empty(out);
            return true;
        }
        if (d->byval_fixed_align == 0u) {
            pir_abi_set_indirect_gp(out, st, d->max_gp);
            return true;
        }
        uint32_t al = d->byval_fixed_align;
        if (d->clamp_byval_align) {
            al = (ly.align > al) ? al : (ly.align > 0u ? ly.align : al);
        }
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = al;
        return true;
    }

    PirType ty = pd->type;
    if (d->i128_vec_indirect &&
        (ty.kind != PIR_TYPE_SCALAR || ty.u.scalar == PIR_SCALAR_I128)) {
        pir_abi_set_indirect_gp(out, st, d->max_gp);
        return true;
    }

    pir_abi_set_direct1(out, ty);
    if (d->max_gp > 0u && ty.kind == PIR_TYPE_SCALAR) {
        uint32_t bytes = pir_scalar_bits(ty.u.scalar, d->word_bytes) / 8u;
        uint32_t words = (bytes + (uint32_t)d->word_bytes - 1u) / (uint32_t)d->word_bytes;
        if (words == 0u) words = 1u;
        out->gp_used = pir_abi_take_gp(st, words, d->max_gp);
    }
    return true;
}

bool pir_abi_simple_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out) {
    const SimpleAbiDesc *d = simple_abi_desc(target);
    return pir_abi_retbuf_indirect(mod, target, agg_ty, d->check_pad_only, d->sret_gp_used, out);
}
