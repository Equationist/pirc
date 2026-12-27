/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared x86 (i386 / x86-64) Machine-Code Encoding & Post-RA Frame Helpers.
 * Header-only so no Makefile edits are required.
 */

#ifndef PIR_BACKEND_X86_COMMON_H
#define PIR_BACKEND_X86_COMMON_H

#include "backend/asm_common.h"
#include "backend/mir.h"
#include "obj/obj.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* =========================================================================
 * Shared x86 Condition Code, ModRM/SIB, ALU, Shift & SSE2 Encoding Helpers
 * ========================================================================= */

static inline bool pir_x86_fits_i8(int64_t v)  { return v >= -128 && v <= 127; }
static inline bool pir_x86_fits_i32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }
static inline bool pir_x86_is_fp_preg(MPReg r) { return r >= 32u && r < 64u; }

static inline uint8_t pir_x86_cc_code(MCond c) {
    static const uint8_t CC[16] = {
        [MCOND_EQ] = 0x4u, [MCOND_NE] = 0x5u, [MCOND_CS] = 0x3u, [MCOND_CC] = 0x2u,
        [MCOND_MI] = 0x8u, [MCOND_PL] = 0x9u, [MCOND_VS] = 0x0u, [MCOND_VC] = 0x1u,
        [MCOND_HI] = 0x7u, [MCOND_LS] = 0x6u, [MCOND_GE] = 0xDu, [MCOND_LT] = 0xCu,
        [MCOND_GT] = 0xFu, [MCOND_LE] = 0xEu, [MCOND_P]  = 0xAu, [MCOND_NP] = 0xBu,
    };
    return ((unsigned)c < 16u) ? CC[(unsigned)c] : 0x4u;
}

static inline uint8_t pir_x86_modrm_reg(uint32_t reg, uint32_t rm) {
    return (uint8_t)(0xC0u | ((reg & 7u) << 3u) | (rm & 7u));
}

static inline void pir_x86_emit_modrm_bd(PirObj *obj, uint32_t sec,
                                         uint32_t reg, uint32_t base, int32_t disp) {
    uint32_t b3 = base & 7u;
    uint32_t mod = (disp == 0 && b3 != 5u) ? 0u : pir_x86_fits_i8(disp) ? 1u : 2u;
    pir_obj_emit_u8(obj, sec, (uint8_t)((mod << 6u) | ((reg & 7u) << 3u) | b3));
    if (b3 == 4u) pir_obj_emit_u8(obj, sec, 0x24u); /* SIB for [esp/rsp + disp] */
    if (mod == 1u)      pir_obj_emit_u8(obj, sec, (uint8_t)(int8_t)disp);
    else if (mod == 2u) pir_obj_emit_u32_le(obj, sec, (uint32_t)disp);
}

static inline void pir_x86_emit_modrm_sib(PirObj *obj, uint32_t sec,
                                          uint32_t reg, uint32_t base, uint32_t idx,
                                          uint32_t scale_log2, int32_t disp) {
    uint32_t b3 = base & 7u;
    uint32_t mod = (disp == 0 && b3 != 5u) ? 0u : pir_x86_fits_i8(disp) ? 1u : 2u;
    pir_obj_emit_u8(obj, sec, (uint8_t)((mod << 6u) | ((reg & 7u) << 3u) | 4u));
    pir_obj_emit_u8(obj, sec, (uint8_t)(((scale_log2 & 3u) << 6u) | ((idx & 7u) << 3u) | b3));
    if (mod == 1u)      pir_obj_emit_u8(obj, sec, (uint8_t)(int8_t)disp);
    else if (mod == 2u) pir_obj_emit_u32_le(obj, sec, (uint32_t)disp);
}

/* Emit ALU reg, imm body (after any 0x66 / REX prefix has been emitted). */
static inline void pir_x86_emit_alu_ri_core(PirObj *obj, uint32_t sec, uint32_t ext,
                                            uint8_t width, uint32_t dst, int64_t imm) {
    if (width == 1u) {
        pir_obj_emit_u8(obj, sec, 0x80u);
        pir_obj_emit_u8(obj, sec, pir_x86_modrm_reg(ext, dst));
        pir_obj_emit_u8(obj, sec, (uint8_t)imm);
    } else if (pir_x86_fits_i8(imm)) {
        pir_obj_emit_u8(obj, sec, 0x83u);
        pir_obj_emit_u8(obj, sec, pir_x86_modrm_reg(ext, dst));
        pir_obj_emit_u8(obj, sec, (uint8_t)(int8_t)imm);
    } else {
        pir_obj_emit_u8(obj, sec, 0x81u);
        pir_obj_emit_u8(obj, sec, pir_x86_modrm_reg(ext, dst));
        if (width == 2u) pir_obj_emit_u16_le(obj, sec, (uint16_t)imm);
        else             pir_obj_emit_u32_le(obj, sec, (uint32_t)imm);
    }
}

/* Emit shift/rotate reg, imm body (after any 0x66 / REX prefix). */
static inline void pir_x86_emit_shift_ri_core(PirObj *obj, uint32_t sec, uint32_t ext,
                                              uint8_t width, uint32_t dst, uint8_t cnt) {
    if (cnt == 1u) {
        pir_obj_emit_u8(obj, sec, width == 1u ? 0xD0u : 0xD1u);
        pir_obj_emit_u8(obj, sec, pir_x86_modrm_reg(ext, dst));
    } else {
        pir_obj_emit_u8(obj, sec, width == 1u ? 0xC0u : 0xC1u);
        pir_obj_emit_u8(obj, sec, pir_x86_modrm_reg(ext, dst));
        pir_obj_emit_u8(obj, sec, cnt);
    }
}

/* Emit shift/rotate reg, CL body (after any 0x66 / REX prefix). */
static inline void pir_x86_emit_shift_cl_core(PirObj *obj, uint32_t sec, uint32_t ext,
                                              uint8_t width, uint32_t dst) {
    pir_obj_emit_u8(obj, sec, width == 1u ? 0xD2u : 0xD3u);
    pir_obj_emit_u8(obj, sec, pir_x86_modrm_reg(ext, dst));
}

/* =========================================================================
 * Shared Post-RA CISC Folding & Switch Tail-Duplication (x86-64 & i386)
 * ========================================================================= */

typedef struct {
    bool     is_64;               /* true on x86-64, false on i386 */
    bool     allow_rip_sym;       /* true on x86-64 (MOP_SYM RIP-relative memory ops) */
    bool     use_vex;             /* true on x86-64 VEX/AVX+ targets (unaligned 16B/32B mem ops) */
    bool     allow_test_mi;       /* true on x86-64 (MI_X64_TEST_MI / MI_X64_TEST_MI_IDX) */
    uint32_t scr_gp_mask;         /* Bitmask of scratch GP reg numbers */
    uint32_t scr_fp_mask;         /* Bitmask of scratch XMM reg numbers */
    uint32_t caller_clob_gp_mask; /* Bitmask of caller-saved GP reg numbers (0 if unused) */
    uint32_t caller_clob_fp_mask; /* Bitmask of caller-saved XMM reg numbers (0 if unused) */
    bool     use_avx512;          /* true on x86-64 AVX-512F+VL+BW+DQ targets */
} X86FoldCfg;

static inline bool pir_x86_kills_scratch(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_JMP: case MI_X64_RET: case MI_X64_TAIL_JMP: case MI_X64_TAIL_JMP_IND:
        case MI_X64_SWITCH_TBL: case MI_X64_UD2:
        case MI_X64_CALL: case MI_X64_CALL_IND:
            return true;
        default:
            return ins->is_call;
    }
}

static inline bool pir_x86_is_barrier(const MInst *ins, bool is_64) {
    if (pir_x86_kills_scratch(ins)) return true;
    switch ((unsigned)ins->op) {
        case MI_X64_JCC:
        case MI_X64_MFENCE: case MI_X64_ATOMIC_RMW: case MI_X64_ATOMIC_CAS:
        case MI_X64_MOV_RSP: case MI_X64_PUSH: case MI_X64_POP:
        case MI_X64_TLS_ADDR:
            return true;
        case MI_X64_IDIV: case MI_X64_DIV: case MI_X64_MUL_1: case MI_X64_IMUL_1:
        case MI_X64_MULX: case MI_X64_VZEROUPPER: case MI_X64_CQO:
            return is_64;
        case MI_VA_START: case MI_CALL_ADJ_DOWN: case MI_CALL_ADJ_UP:
            return !is_64;
        default:
            return false;
    }
}

static inline bool pir_x86_inst_reads_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_JCC: case MI_X64_SETCC: case MI_X64_CMOVCC:
        case MI_X64_ADC_RR: case MI_X64_ADC_RI:
        case MI_X64_SBB_RR: case MI_X64_SBB_RI:
            return true;
        default:
            return false;
    }
}

static inline bool pir_x86_is_foldable_alu_rr(MOpcode op) {
    return op == MI_X64_ADD_RR || op == MI_X64_SUB_RR || op == MI_X64_AND_RR ||
           op == MI_X64_OR_RR  || op == MI_X64_XOR_RR || op == MI_X64_IMUL_RR;
}

static inline bool pir_x86_is_foldable_alu_ri(MOpcode op) {
    return op == MI_X64_ADD_RI || op == MI_X64_SUB_RI || op == MI_X64_AND_RI ||
           op == MI_X64_OR_RI  || op == MI_X64_XOR_RI;
}

static inline bool pir_x86_is_foldable_fp_rr(MOpcode op, uint8_t w, bool use_vex, bool use_avx512) {
    if (w == 4u) {
        return op == MI_X64_ADDSS || op == MI_X64_SUBSS || op == MI_X64_MULSS ||
               op == MI_X64_DIVSS || op == MI_X64_UCOMISS;
    }
    if (w == 8u) {
        return op == MI_X64_ADDSD || op == MI_X64_SUBSD || op == MI_X64_MULSD ||
               op == MI_X64_DIVSD || op == MI_X64_UCOMISD;
    }
    if ((use_vex && (w == 16u || w == 32u)) || (use_avx512 && w == 64u)) {
        switch ((unsigned)op) {
            case MI_X64_ADDPS: case MI_X64_ADDPD:
            case MI_X64_SUBPS: case MI_X64_SUBPD:
            case MI_X64_MULPS: case MI_X64_MULPD:
            case MI_X64_DIVPS: case MI_X64_DIVPD:
            case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
            case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
            case MI_X64_PAND:  case MI_X64_POR:   case MI_X64_PXOR:
                return true;
            default:
                return false;
        }
    }
    return false;
}

static inline bool pir_x86_is_bcast_fp_op(MOpcode op, uint8_t eb, bool *out_comm) {
    if (eb == 4u) {
        switch ((unsigned)op) {
            case MI_X64_ADDPS: case MI_X64_MULPS:
            case MI_X64_PADDD: case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR:
                *out_comm = true; return true;
            case MI_X64_SUBPS: case MI_X64_DIVPS: case MI_X64_PSUBD:
                *out_comm = false; return true;
            default:
                return false;
        }
    }
    if (eb == 8u) {
        switch ((unsigned)op) {
            case MI_X64_ADDPD: case MI_X64_MULPD: case MI_X64_PADDQ:
                *out_comm = true; return true;
            case MI_X64_SUBPD: case MI_X64_DIVPD: case MI_X64_PSUBQ:
                *out_comm = false; return true;
            default:
                return false;
        }
    }
    return false;
}

static inline bool pir_x86_is_comm_fp_or_vec(MOpcode op) {
    return op == MI_X64_ADDSS || op == MI_X64_ADDSD ||
           op == MI_X64_MULSS || op == MI_X64_MULSD ||
           op == MI_X64_ADDPS || op == MI_X64_ADDPD ||
           op == MI_X64_MULPS || op == MI_X64_MULPD ||
           op == MI_X64_PADDB || op == MI_X64_PADDW ||
           op == MI_X64_PADDD || op == MI_X64_PADDQ ||
           op == MI_X64_PAND  || op == MI_X64_POR   ||
           op == MI_X64_PXOR;
}

/* Convert FMA3 aux_id = (form << 2) | sign when swapping ops[1] and ops[2]:
 *   form 0 (213: op0*op1 + op2) <-> form 2 (132: op0*op2 + op1)
 *   form 1 (231: op1*op2 + op0) ->  form 1 (231: op2*op1 + op0). */
static inline uint32_t pir_x86_fma_swap_s1_s2_aux(uint32_t aux_id) {
    uint32_t sign = aux_id & 3u;
    uint32_t form = (aux_id >> 2u) & 3u;
    uint32_t nform = (form == 0u) ? 2u : (form == 2u) ? 0u : 1u;
    return (nform << 2u) | sign;
}

/* Return true iff non-volatile load `ld` (producing `dst_reg`) can legally sink past `mid`. */
static inline bool pir_x86_can_skip_over_for_load(const MInst *mid, const MInst *ld,
                                                  MPReg dst_reg, const X86FoldCfg *cfg) {
    if (mid->op == MI_NOP) return true;
    if (mid->is_volatile || mid->is_call || pir_x86_is_barrier(mid, cfg->is_64)) return false;

    bool is_idx = (ld->op == MI_X64_MOV_RM_IDX || ld->op == MI_X64_MOVX_RM_IDX);
    bool has_base = (ld->ops[1].kind == MOP_PREG);
    MPReg base_reg = has_base ? ld->ops[1].u.preg : MREG_NONE;
    bool has_idx = is_idx && (ld->ops[2].kind == MOP_PREG);
    MPReg idx_reg = has_idx ? ld->ops[2].u.preg : MREG_NONE;

    switch ((unsigned)mid->op) {
        /* Pure register-only ops and read-only memory loads (no memory stores, no implicit regs). */
        case MI_X64_MOV_RR: case MI_X64_MOV_RI: case MI_X64_MOVSX: case MI_X64_MOVZX:
        case MI_X64_LEA: case MI_X64_LEA_IDX: case MI_X64_SYM_ADDR:
        case MI_X64_MOVX_RR: case MI_X64_MOVX_RI: case MI_X64_MOV_G2X: case MI_X64_MOV_X2G:
        case MI_X64_ADD_RR: case MI_X64_ADD_RI: case MI_X64_SUB_RR: case MI_X64_SUB_RI:
        case MI_X64_ADC_RR: case MI_X64_ADC_RI: case MI_X64_SBB_RR: case MI_X64_SBB_RI:
        case MI_X64_SHRD_RI: case MI_X64_SHLD_RI: case MI_X64_IMUL_RR: case MI_X64_IMUL_RRI:
        case MI_X64_AND_RR: case MI_X64_AND_RI: case MI_X64_OR_RR: case MI_X64_OR_RI:
        case MI_X64_XOR_RR: case MI_X64_XOR_RI: case MI_X64_NEG: case MI_X64_NOT:
        case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI:
        case MI_X64_ROL_RI: case MI_X64_ROR_RI:
        case MI_X64_BSR: case MI_X64_BSF: case MI_X64_BSWAP:
        case MI_X64_SHLX: case MI_X64_SHRX: case MI_X64_SARX: case MI_X64_RORX: case MI_X64_BZHI:
        case MI_X64_CMP_RR: case MI_X64_CMP_RI: case MI_X64_TEST_RR: case MI_X64_TEST_RI:
        case MI_X64_BT_RR: case MI_X64_SETCC: case MI_X64_CMOVCC:
        case MI_X64_ANDPS: case MI_X64_XORPS:
        case MI_X64_ADDSS: case MI_X64_ADDSD: case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD: case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD: case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_CVTSI2SS: case MI_X64_CVTSI2SD:
        case MI_X64_CVTTSS2SI: case MI_X64_CVTTSD2SI:
        case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
        case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
        case MI_X64_PMULLW: case MI_X64_VPMULLD: case MI_X64_VPMULLQ:
        case MI_X64_VPBROADCAST: case MI_X64_VFMADD213:
        case MI_X64_VPSLLV: case MI_X64_VPSRLV: case MI_X64_VPSRAV:
        case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR: case MI_X64_PANDN:
        case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
        case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
        case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD: case MI_X64_PCMPEQQ:
        case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD: case MI_X64_PCMPGTQ:
        case MI_X64_CMPPS: case MI_X64_CMPPD: case MI_X64_VPCMP_MASK:
        case MI_X64_PSHUFD: case MI_X64_SHUFPS: case MI_X64_UNPCKLPS: case MI_X64_UNPCKHPS:
        case MI_X64_VPSHUFLW: case MI_X64_VPSHUFHW: case MI_X64_VPMOVX:
        case MI_X64_VPERM2I128: case MI_X64_VPERMQ: case MI_X64_VSHUFI64X2:
        case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKLDQ:
        case MI_X64_PUNPCKLQDQ: case MI_X64_PUNPCKHQDQ:
        case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ:
        case MI_X64_PMAXUB: case MI_X64_PMINUB:
        case MI_X64_PMAXUW: case MI_X64_PMINUW:
        case MI_X64_PMAXUD: case MI_X64_PMINUD:
        case MI_X64_PMINSB: case MI_X64_PMAXSB:
        case MI_X64_PMINSW: case MI_X64_PMAXSW:
        case MI_X64_PMINSD: case MI_X64_PMAXSD:
        case MI_X64_MINPS:  case MI_X64_MAXPS:
        case MI_X64_MINPD:  case MI_X64_MAXPD:
        case MI_X64_PBLENDVB:
        case MI_X64_VEXTRACTI128: case MI_X64_VINSERTI128: case MI_X64_VPINSR:
        case MI_X64_PSLLW_I: case MI_X64_PSLLD_I: case MI_X64_PSLLQ_I:
        case MI_X64_PSRLW_I: case MI_X64_PSRLD_I: case MI_X64_PSRLQ_I:
        case MI_X64_PSRAW_I: case MI_X64_PSRAD_I:
        case MI_X64_MOV_RM: case MI_X64_MOV_RM_IDX:
        case MI_X64_MOVX_RM: case MI_X64_MOVX_RM_IDX:
        case MI_X64_ALU_RM: case MI_X64_ALU_RM_IDX:
        case MI_X64_CMP_RM: case MI_X64_CMP_RM_IDX:
        case MI_X64_CMP_MI: case MI_X64_CMP_MI_IDX:
        case MI_X64_TEST_MI: case MI_X64_TEST_MI_IDX:
        case MI_X64_FP_RM: case MI_X64_FP_RM_IDX:
        case MI_X64_VFMADD213_RM: case MI_X64_VFMADD213_RM_IDX:
            break;

        case MI_X64_VPBLENDD: {
            if (mid->width == 64u) return false;
            for (uint8_t m = 0u; m < mid->op_count; ++m) {
                if (mid->ops[m].kind == MOP_PREG && x64_reg_num(mid->ops[m].u.preg) >= 16u) {
                    return false;
                }
            }
            break;
        }

        /* Non-overlapping stack-slot store when `ld` is also a stack-slot load off the same base. */
        case MI_X64_MOV_MR: case MI_X64_MOV_MI: case MI_X64_MOVX_MR: {
            if (is_idx || !has_base || (base_reg != X64_RBP && base_reg != X64_RSP)) return false;
            if (ld->ops[2].kind != MOP_IMM || ld->width == 0u) return false;
            if (mid->op_count < 3u || mid->ops[1].kind != MOP_PREG ||
                mid->ops[1].u.preg != base_reg || mid->ops[2].kind != MOP_IMM ||
                mid->width == 0u) {
                return false;
            }
            /* i386 8-bit store of esi/edi/ebp borrows eax/ecx via xchg. */
            if (!cfg->is_64 && mid->op == MI_X64_MOV_MR && mid->width == 1u &&
                mid->ops[0].kind == MOP_PREG && x64_reg_num(mid->ops[0].u.preg) >= 4u) {
                return false;
            }
            int64_t l0 = ld->ops[2].u.imm;
            int64_t s0 = mid->ops[2].u.imm;
            if (!pir_x86_fits_i32(l0) || !pir_x86_fits_i32(s0)) return false;
            int64_t l1 = l0 + (int64_t)ld->width;
            int64_t s1 = s0 + (int64_t)mid->width;
            if (!(l1 <= s0 || s1 <= l0)) return false;
            break;
        }

        default:
            return false;
    }

    for (uint8_t m = 0u; m < mid->op_count; ++m) {
        if (mid->ops[m].kind != MOP_PREG) continue;
        MPReg p = mid->ops[m].u.preg;
        if (p == dst_reg) return false;
        if (mid->ops[m].is_def) {
            if (has_base && p == base_reg) return false;
            if (has_idx && p == idx_reg) return false;
        }
    }
    return true;
}

static inline bool pir_x86_gp_dead_after_in_blk(const MInst *insts, uint32_t len, uint32_t pos,
                                                MPReg r, const X86FoldCfg *cfg) {
    if (pir_x86_is_fp_preg(r)) return false;
    uint32_t rn = x64_reg_num(r) & (cfg->is_64 ? 15u : 7u);
    uint32_t bit = 1u << rn;
    bool is_scr = (cfg->scr_gp_mask & bit) != 0u;
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *nx = &insts[k];
        if (nx->op == MI_NOP) continue;
        bool reads = false, writes_full = false;
        for (uint8_t m = 0u; m < nx->op_count; ++m) {
            if (nx->ops[m].kind == MOP_PREG && nx->ops[m].u.preg == r) {
                if (nx->ops[m].is_use) {
                    reads = true;
                } else if (nx->ops[m].is_def) {
                    if (!cfg->is_64 || (nx->width >= 4u && nx->op != MI_X64_SETCC)) {
                        writes_full = true;
                    }
                }
            }
        }
        if (!cfg->is_64) {
            /* i386 8-bit store of esi/edi/ebp borrows eax/ecx via xchg; call/ret read esp. */
            if (nx->op == MI_X64_MOV_MR && nx->width == 1u && nx->ops[0].kind == MOP_PREG &&
                x64_reg_num(nx->ops[0].u.preg) >= 4u && (rn == 0u || rn == 1u)) {
                reads = true;
            }
            if ((nx->is_call || nx->op == MI_X64_RET) && rn == 4u) reads = true;
        }
        if (reads) return false;
        if (cfg->is_64 && nx->op == MI_X64_JCC && is_scr) continue;
        if (cfg->is_64 && nx->op == MI_X64_RET) {
            return (cfg->caller_clob_gp_mask & bit) != 0u;
        }
        if (cfg->is_64 && (nx->op == MI_X64_CALL || nx->op == MI_X64_CALL_IND) &&
            (nx->aux_id2 & 0x80000000u) != 0u) {
            if ((nx->aux_id2 & bit) != 0u) return false;
            return (cfg->caller_clob_gp_mask & bit) != 0u;
        }
        if (pir_x86_kills_scratch(nx)) return is_scr;
        if (pir_x86_is_barrier(nx, cfg->is_64)) return false;
        if (writes_full) return true;
    }
    return is_scr;
}

static inline bool pir_x86_xmm_dead_after_in_blk(const MInst *insts, uint32_t len, uint32_t pos,
                                                 MPReg r, const X86FoldCfg *cfg) {
    if (!pir_x86_is_fp_preg(r)) return false;
    uint32_t rn = x64_reg_num(r) & (cfg->is_64 ? 31u : 7u);
    uint32_t bit = 1u << rn;
    bool is_scr = (cfg->scr_fp_mask & bit) != 0u;
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *nx = &insts[k];
        if (nx->op == MI_NOP) continue;
        bool reads = false, writes_pure = false;
        for (uint8_t m = 0u; m < nx->op_count; ++m) {
            if (nx->ops[m].kind == MOP_PREG && nx->ops[m].u.preg == r) {
                if (nx->ops[m].is_use) reads = true;
                else if (nx->ops[m].is_def) writes_pure = true;
            }
        }
        if (reads) return false;
        if (!cfg->is_64 && nx->op == MI_X64_RET && r == X64_XMM(0u) &&
            (nx->width == 4u || nx->width == 8u)) {
            return false;
        }
        if (cfg->is_64 && nx->op == MI_X64_RET) {
            return (cfg->caller_clob_fp_mask & bit) != 0u;
        }
        if (cfg->is_64 && (nx->op == MI_X64_CALL || nx->op == MI_X64_CALL_IND) &&
            (nx->aux_id2 & 0x80000000u) != 0u) {
            if (rn < 15u && (nx->aux_id2 & (1u << (16u + rn))) != 0u) return false;
            return (cfg->caller_clob_fp_mask & bit) != 0u;
        }
        if (cfg->is_64 && nx->op == MI_X64_JCC && is_scr) continue;
        if (pir_x86_kills_scratch(nx)) return is_scr;
        if (pir_x86_is_barrier(nx, cfg->is_64)) return false;
        if (writes_pure) return true;
    }
    return is_scr;
}

static inline bool pir_x86_inst_clobbers_flags(const MInst *nx) {
    switch ((unsigned)nx->op) {
        case MI_X64_JMP: case MI_X64_RET:
        case MI_X64_TAIL_JMP: case MI_X64_TAIL_JMP_IND:
        case MI_X64_CMP_RR: case MI_X64_CMP_RI:
        case MI_X64_CMP_RM: case MI_X64_CMP_RM_IDX:
        case MI_X64_CMP_MI: case MI_X64_CMP_MI_IDX:
        case MI_X64_TEST_RR: case MI_X64_TEST_RI:
        case MI_X64_TEST_MI: case MI_X64_TEST_MI_IDX:
        case MI_X64_BT_RR:
        case MI_X64_ADD_RR: case MI_X64_ADD_RI: case MI_X64_SUB_RR: case MI_X64_SUB_RI:
        case MI_X64_AND_RR: case MI_X64_AND_RI: case MI_X64_OR_RR:  case MI_X64_OR_RI:
        case MI_X64_XOR_RR: case MI_X64_XOR_RI:
        case MI_X64_ALU_RM: case MI_X64_ALU_RM_IDX: case MI_X64_ALU_MI:
        case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CALL: case MI_X64_CALL_IND:
            return true;
        default:
            return false;
    }
}

static inline bool pir_x86_flags_only_mask(const MInst *insts, uint32_t len,
                                           uint32_t pos, bool is_64,
                                           uint32_t allowed_cond_mask) {
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *nx = &insts[k];
        if (nx->op == MI_NOP) continue;
        if (nx->op == MI_X64_JCC && nx->op_count >= 1u && nx->ops[0].kind == MOP_COND) {
            unsigned c = (unsigned)nx->ops[0].u.cond;
            if (c >= 16u || (allowed_cond_mask & (1u << c)) == 0u) return false;
            continue;
        }
        if (nx->op == MI_X64_SETCC && nx->op_count >= 2u && nx->ops[1].kind == MOP_COND) {
            unsigned c = (unsigned)nx->ops[1].u.cond;
            if (c >= 16u || (allowed_cond_mask & (1u << c)) == 0u) return false;
            continue;
        }
        if (nx->op == MI_X64_CMOVCC && nx->op_count >= 3u && nx->ops[2].kind == MOP_COND) {
            unsigned c = (unsigned)nx->ops[2].u.cond;
            if (c >= 16u || (allowed_cond_mask & (1u << c)) == 0u) return false;
            continue;
        }
        if (pir_x86_inst_reads_flags(nx)) return false;
        if (pir_x86_inst_clobbers_flags(nx)) return true;
        if (pir_x86_is_barrier(nx, is_64)) return false;
    }
    return true;
}

static inline bool pir_x86_flags_dead_after_in_blk(const MInst *insts, uint32_t len,
                                                   uint32_t pos, bool is_64) {
    return pir_x86_flags_only_mask(insts, len, pos, is_64, 0u);
}

/* Shared post-RA CISC folding for spill reloads and read-modify-write spill updates. */
static inline void x86_cisc_fold_block(MBlock *blk, const X86FoldCfg *cfg) {
    MInst *insts = blk->insts.data;
    uint32_t len = blk->insts.len;
    if (len < 2u) return;

    const uint32_t CC_EQ_NE = (1u << (unsigned)MCOND_EQ) | (1u << (unsigned)MCOND_NE);
    const uint32_t CC_ZF_SF = CC_EQ_NE | (1u << (unsigned)MCOND_MI) | (1u << (unsigned)MCOND_PL);
    const uint32_t CC_EQ_U  = CC_EQ_NE | (1u << (unsigned)MCOND_CC) | (1u << (unsigned)MCOND_CS) |
                              (1u << (unsigned)MCOND_HI) | (1u << (unsigned)MCOND_LS);
    const uint32_t CC_CMP   = CC_EQ_U  | (1u << (unsigned)MCOND_LT) | (1u << (unsigned)MCOND_LE) |
                              (1u << (unsigned)MCOND_GT) | (1u << (unsigned)MCOND_GE);

    /* A. Spilled-counter / global RMW folding -> MI_X64_ALU_MI, and VEX select -> VPBLENDVB. */
    for (uint32_t j = 0u; j + 2u < len; ++j) {
        MInst *m0 = &insts[j], *m1 = &insts[j + 1u], *m2 = &insts[j + 2u];
        if (m0->is_volatile || m1->is_volatile || m2->is_volatile) continue;

        /* A0. VEX/EVEX lane-mask select: vpand + vpandn + vpor(aux_id==1) -> vpblendvb / vpternlogd. */
        if (cfg->is_64 && cfg->use_vex &&
            (m0->width == 8u || m0->width == 16u || m0->width == 32u ||
             (cfg->use_avx512 && m0->width == 64u)) &&
            m1->width == m0->width && m2->width == m0->width &&
            m0->op_count == 3u && m1->op_count == 3u && m2->op_count == 3u &&
            m2->op == MI_X64_POR && m2->aux_id == 1u &&
            ((m0->op == MI_X64_PAND && m1->op == MI_X64_PANDN) ||
             (m0->op == MI_X64_PANDN && m1->op == MI_X64_PAND)) &&
            m0->ops[0].kind == MOP_PREG && m0->ops[1].kind == MOP_PREG && m0->ops[2].kind == MOP_PREG &&
            m1->ops[0].kind == MOP_PREG && m1->ops[1].kind == MOP_PREG && m1->ops[2].kind == MOP_PREG &&
            m2->ops[0].kind == MOP_PREG && m2->ops[1].kind == MOP_PREG && m2->ops[2].kind == MOP_PREG) {
            MPReg d0 = m0->ops[0].u.preg, d1 = m1->ops[0].u.preg, dst = m2->ops[0].u.preg;
            MPReg mask = m0->ops[1].u.preg;
            MPReg p2a = m2->ops[1].u.preg, p2b = m2->ops[2].u.preg;
            bool m2_uses_d0_d1 = (d0 != d1) && ((p2a == d0 && p2b == d1) || (p2a == d1 && p2b == d0));
            if (m2_uses_d0_d1 && m1->ops[1].u.preg == mask &&
                d0 != mask && d0 != m1->ops[2].u.preg &&
                (d0 == dst || pir_x86_xmm_dead_after_in_blk(insts, len, j + 2u, d0, cfg)) &&
                (d1 == dst || pir_x86_xmm_dead_after_in_blk(insts, len, j + 2u, d1, cfg))) {
                MPReg tv = (m0->op == MI_X64_PAND) ? m0->ops[2].u.preg : m1->ops[2].u.preg;
                MPReg fv = (m0->op == MI_X64_PAND) ? m1->ops[2].u.preg : m0->ops[2].u.preg;
                bool any_hi = (x64_reg_num(dst) >= 16u || x64_reg_num(fv) >= 16u ||
                               x64_reg_num(tv)  >= 16u || x64_reg_num(mask) >= 16u);
                bool use_ternlog = (m0->width == 64u) ||
                                   (cfg->use_avx512 &&
                                    (any_hi || dst == mask || dst == tv || dst == fv));
                if (use_ternlog || (!any_hi && m0->width <= 32u)) {
                    MInst bl = minst_make_4(MI_X64_PBLENDVB, m0->width, m2->loc_idx,
                        mop_preg_def(dst), mop_preg_use(fv), mop_preg_use(tv), mop_preg_use(mask));
                    if (use_ternlog) bl.aux_id = 1u; /* EVEX vpternlogd select */
                    *m0 = bl;
                    m1->op = MI_NOP; m1->op_count = 0u;
                    m2->op = MI_NOP; m2->op_count = 0u;
                    j += 2u;
                    continue;
                }
            }
        }

        /* A0b. AVX-512 embedded broadcast {1toN}: MOVX_RM(4/8B) + VPBROADCAST + vec_op/FMA -> {1toN}. */
        if (cfg->is_64 && cfg->use_avx512 &&
            (m0->op == MI_X64_MOVX_RM || m0->op == MI_X64_MOVX_RM_IDX) &&
            (m0->width == 4u || m0->width == 8u) && m0->aux_lane2 == 0u &&
            m0->ops[0].kind == MOP_PREG &&
            ((m0->op == MI_X64_MOVX_RM &&
              (m0->ops[1].kind == MOP_PREG || (cfg->allow_rip_sym && m0->ops[1].kind == MOP_SYM)) &&
              m0->ops[2].kind == MOP_IMM) ||
             (m0->op == MI_X64_MOVX_RM_IDX && m0->ops[1].kind == MOP_PREG &&
              m0->ops[2].kind == MOP_PREG && m0->ops[3].kind == MOP_IMM)) &&
            m1->op == MI_X64_VPBROADCAST && m1->op_count == 2u &&
            (m1->width == 16u || m1->width == 32u || m1->width == 64u) &&
            m1->aux_width == m0->width &&
            m1->ops[0].kind == MOP_PREG && m1->ops[1].kind == MOP_PREG &&
            m1->ops[1].u.preg == m0->ops[0].u.preg &&
            m2->width == m1->width) {
            MPReg x0 = m0->ops[0].u.preg;
            MPReg x1 = m1->ops[0].u.preg;
            bool is_idx = (m0->op == MI_X64_MOVX_RM_IDX);
            bool x0_dead = (x0 == x1)
                ? true /* checked via x1_dead below */
                : pir_x86_xmm_dead_after_in_blk(insts, len, j + 1u, x0, cfg);
            bool is_comm = false;
            if (x0_dead && pir_x86_is_bcast_fp_op(m2->op, m0->width, &is_comm) &&
                m2->op_count == 3u && m2->ops[0].kind == MOP_PREG &&
                m2->ops[1].kind == MOP_PREG && m2->ops[2].kind == MOP_PREG) {
                bool match_rhs = (m2->ops[2].u.preg == x1 && m2->ops[1].u.preg != x1);
                bool match_lhs = (!match_rhs && is_comm &&
                                  m2->ops[1].u.preg == x1 && m2->ops[2].u.preg != x1);
                if ((match_rhs || match_lhs) &&
                    (m2->ops[0].u.preg == x1 ||
                     pir_x86_xmm_dead_after_in_blk(insts, len, j + 2u, x1, cfg))) {
                    MOperand src1_op = match_rhs ? m2->ops[1] : m2->ops[2];
                    MInst fm = is_idx
                        ? minst_make_5(MI_X64_FP_RM_IDX, m2->width, m2->loc_idx,
                            m2->ops[0], src1_op, m0->ops[1], m0->ops[2], m0->ops[3])
                        : minst_make_4(MI_X64_FP_RM, m2->width, m2->loc_idx,
                            m2->ops[0], src1_op, m0->ops[1], m0->ops[2]);
                    fm.aux_id    = (uint32_t)m2->op;
                    fm.aux_width = m0->aux_width;
                    fm.aux_lane2 = 1u; /* EVEX {1toN} broadcast */
                    *m0 = fm;
                    m1->op = MI_NOP; m1->op_count = 0u;
                    m2->op = MI_NOP; m2->op_count = 0u;
                    j += 2u;
                    continue;
                }
            } else if (x0_dead && m2->op == MI_X64_VFMADD213 && m2->op_count == 3u &&
                       m2->aux_width == m0->width &&
                       m2->ops[0].kind == MOP_PREG && m2->ops[1].kind == MOP_PREG &&
                       m2->ops[2].kind == MOP_PREG && m2->ops[0].u.preg != x1) {
                bool match_s2 = (m2->ops[2].u.preg == x1 && m2->ops[1].u.preg != x1);
                bool match_s1 = (!match_s2 && m2->ops[1].u.preg == x1 && m2->ops[2].u.preg != x1);
                if ((match_s2 || match_s1) &&
                    pir_x86_xmm_dead_after_in_blk(insts, len, j + 2u, x1, cfg)) {
                    MOperand src1_op = match_s2 ? m2->ops[1] : m2->ops[2];
                    MInst fm = is_idx
                        ? minst_make_5(MI_X64_VFMADD213_RM_IDX, m2->width, m2->loc_idx,
                            m2->ops[0], src1_op, m0->ops[1], m0->ops[2], m0->ops[3])
                        : minst_make_4(MI_X64_VFMADD213_RM, m2->width, m2->loc_idx,
                            m2->ops[0], src1_op, m0->ops[1], m0->ops[2]);
                    fm.aux_id    = match_s2 ? m2->aux_id : pir_x86_fma_swap_s1_s2_aux(m2->aux_id);
                    fm.aux_width = m2->aux_width;
                    fm.aux_lane2 = (uint8_t)(0x80u | (is_idx ? (m0->aux_width & 3u) : 0u));
                    *m0 = fm;
                    m1->op = MI_NOP; m1->op_count = 0u;
                    m2->op = MI_NOP; m2->op_count = 0u;
                    j += 2u;
                    continue;
                }
            }
        }

        bool w_ok = (m0->width == 4u) ||
                    (cfg->is_64 && (m0->width == 1u || m0->width == 2u || m0->width == 8u));
        if (m0->op != MI_X64_MOV_RM || !w_ok || m0->is_signed) continue;
        if (m2->op != MI_X64_MOV_MR || m2->width != m0->width) continue;
        if (m0->ops[0].kind != MOP_PREG || m0->ops[2].kind != MOP_IMM) continue;
        if (m2->ops[0].kind != MOP_PREG || m2->ops[2].kind != MOP_IMM) continue;
        MPReg r1     = m0->ops[0].u.preg;
        MPReg r2     = m2->ops[0].u.preg;
        int64_t disp = m0->ops[2].u.imm;
        if (m2->ops[2].u.imm != disp) continue;
        bool same_base = false;
        if (m0->ops[1].kind == MOP_PREG && m2->ops[1].kind == MOP_PREG) {
            MPReg b0 = m0->ops[1].u.preg;
            same_base = (b0 != r1 && b0 != r2 && b0 == m2->ops[1].u.preg);
        } else if (cfg->allow_rip_sym && m0->ops[1].kind == MOP_SYM && m2->ops[1].kind == MOP_SYM &&
                   m0->ops[1].u.sym.name && m2->ops[1].u.sym.name) {
            same_base = (m0->ops[1].u.sym.offset == m2->ops[1].u.sym.offset &&
                         strcmp(m0->ops[1].u.sym.name, m2->ops[1].u.sym.name) == 0);
        }
        if (!same_base) continue;

        MOpcode alu_ri = MI_NOP;
        int64_t imm = 0;
        bool is_lea = false;
        bool narrow_promo = false;
        if (r1 == r2 && pir_x86_is_foldable_alu_ri(m1->op) &&
            (m1->width == m0->width || (cfg->is_64 && m0->width <= 2u && m1->width == 4u)) &&
            m1->ops[0].kind == MOP_PREG && m1->ops[0].u.preg == r1 &&
            m1->ops[1].kind == MOP_IMM && (!cfg->is_64 || pir_x86_fits_i32(m1->ops[1].u.imm))) {
            alu_ri = m1->op;
            imm    = m1->ops[1].u.imm;
            narrow_promo = (m1->width != m0->width);
        } else if (m1->op == MI_X64_LEA && m1->aux_id == 0u &&
                   (!cfg->is_64 || m1->width == m0->width ||
                    (m0->width <= 4u && (m1->width == 4u || m1->width == 8u))) &&
                   m1->ops[0].kind == MOP_PREG && m1->ops[0].u.preg == r2 &&
                   m1->ops[1].kind == MOP_PREG && m1->ops[1].u.preg == r1 &&
                   m1->ops[2].kind == MOP_IMM && (!cfg->is_64 || pir_x86_fits_i32(m1->ops[2].u.imm))) {
            is_lea = true;
            if (m1->ops[2].u.imm < 0 && m1->ops[2].u.imm != INT32_MIN) {
                alu_ri = MI_X64_SUB_RI;
                imm    = -m1->ops[2].u.imm;
            } else {
                alu_ri = MI_X64_ADD_RI;
                imm    = m1->ops[2].u.imm;
            }
        }
        if (alu_ri == MI_NOP) continue;
        if (m0->width == 1u)      imm = (int64_t)(int8_t)imm;
        else if (m0->width == 2u) imm = (int64_t)(int16_t)imm;

        /* Optional 4->1 refcount fold: mov+lea/alu+mov+test(r2,r2)/cmp(r2,0) -> add/sub [mem], imm
         * when consumers only inspect ZF/SF (je/jne/js/jns). */
        bool fold_m3 = false;
        if (!narrow_promo && j + 3u < len) {
            MInst *m3 = &insts[j + 3u];
            bool is_test_self = (m3->op == MI_X64_TEST_RR && m3->width == m0->width &&
                                 m3->ops[0].kind == MOP_PREG && m3->ops[1].kind == MOP_PREG &&
                                 m3->ops[0].u.preg == r2 && m3->ops[1].u.preg == r2);
            bool is_cmp_zero  = (m3->op == MI_X64_CMP_RI && m3->width == m0->width &&
                                 m3->ops[0].kind == MOP_PREG && m3->ops[0].u.preg == r2 &&
                                 m3->ops[1].kind == MOP_IMM && m3->ops[1].u.imm == 0);
            if ((is_test_self || is_cmp_zero) && !m3->is_volatile &&
                pir_x86_flags_only_mask(insts, len, j + 3u, cfg->is_64, CC_ZF_SF) &&
                pir_x86_gp_dead_after_in_blk(insts, len, j + 3u, r2, cfg) &&
                (r1 == r2 || pir_x86_gp_dead_after_in_blk(insts, len, j + 3u, r1, cfg))) {
                fold_m3 = true;
            }
        }

        if (!fold_m3) {
            if ((is_lea || narrow_promo) &&
                !pir_x86_flags_dead_after_in_blk(insts, len, j + 2u, cfg->is_64)) continue;
            if (!pir_x86_gp_dead_after_in_blk(insts, len, j + 2u, r2, cfg)) continue;
            if (r1 != r2 && !pir_x86_gp_dead_after_in_blk(insts, len, j + 2u, r1, cfg)) continue;
        }

        MInst rmw = minst_make_3(MI_X64_ALU_MI, m0->width, m1->loc_idx,
            mop_imm(imm), m0->ops[1], mop_imm(disp));
        rmw.aux_id = (uint32_t)alu_ri;
        *m0 = rmw;
        m1->op = MI_NOP; m1->op_count = 0u;
        m2->op = MI_NOP; m2->op_count = 0u;
        if (fold_m3) {
            insts[j + 3u].op = MI_NOP;
            insts[j + 3u].op_count = 0u;
            j += 3u;
        } else {
            j += 2u;
        }
    }

    uint32_t w = 0u;
    for (uint32_t j = 0u; j < len; ++j) {
        if (insts[j].op != MI_NOP) insts[w++] = insts[j];
    }
    len = w;
    blk->insts.len = len;
    if (len < 2u) return;

    /* B. Spill-reload + LEA + copy + ALU / CMP / TEST / FP folding. */
    uint32_t max_passes = cfg->is_64 ? 2u : 1u;
    for (uint32_t pass = 0u; pass < max_passes; ++pass) {
        bool changed = false;
        for (uint32_t j = 0u; j < len; ++j) {
            MInst *cur = &insts[j];
            if (cur->op == MI_NOP) continue;
            if (cfg->is_64) {
                if (cur->op == MI_X64_MOV_RR && cur->width == 8u &&
                    cur->ops[0].kind == MOP_PREG && cur->ops[1].kind == MOP_PREG &&
                    cur->ops[0].u.preg == cur->ops[1].u.preg) {
                    cur->op = MI_NOP; cur->op_count = 0u;
                    changed = true;
                    continue;
                }
                if (cur->op == MI_X64_MOVX_RR &&
                    cur->ops[0].kind == MOP_PREG && cur->ops[1].kind == MOP_PREG &&
                    cur->ops[0].u.preg == cur->ops[1].u.preg) {
                    cur->op = MI_NOP; cur->op_count = 0u;
                    changed = true;
                    continue;
                }
                if (cur->op == MI_X64_LEA && cur->width == 8u && cur->aux_id == 0u &&
                    cur->op_count == 3u && cur->ops[0].kind == MOP_PREG &&
                    cur->ops[1].kind == MOP_PREG && cur->ops[2].kind == MOP_IMM &&
                    cur->ops[2].u.imm == 0) {
                    if (cur->ops[0].u.preg == cur->ops[1].u.preg) {
                        cur->op = MI_NOP; cur->op_count = 0u;
                        changed = true;
                        continue;
                    }
                    *cur = minst_make_2(MI_X64_MOV_RR, 8u, cur->loc_idx,
                        mop_preg_def(cur->ops[0].u.preg), mop_preg_use(cur->ops[1].u.preg));
                    changed = true;
                }
                if (cur->width == 8u && cur->op_count == 2u &&
                    cur->ops[0].kind == MOP_PREG && cur->ops[1].kind == MOP_IMM) {
                    int64_t imm = cur->ops[1].u.imm;
                    if (((cur->op == MI_X64_ADD_RI || cur->op == MI_X64_SUB_RI ||
                          cur->op == MI_X64_OR_RI  || cur->op == MI_X64_XOR_RI) &&
                         imm == 0 && pir_x86_flags_dead_after_in_blk(insts, len, j, true)) ||
                        (cur->op == MI_X64_AND_RI && imm == -1 &&
                         pir_x86_flags_dead_after_in_blk(insts, len, j, true)) ||
                        ((cur->op == MI_X64_SHL_RI || cur->op == MI_X64_SHR_RI ||
                          cur->op == MI_X64_SAR_RI || cur->op == MI_X64_ROL_RI ||
                          cur->op == MI_X64_ROR_RI) && (imm & 63) == 0)) {
                        cur->op = MI_NOP; cur->op_count = 0u;
                        changed = true;
                        continue;
                    }
                }
            }
            if (j + 1u >= len) continue;
            MInst *ld = cur;
            if (ld->is_volatile) continue;
            MInst *nx_adj = &insts[j + 1u];

            /* B1. (x86-64) Fold `lea rD, [lbase + ldisp]` into following `[rD + ...]` memory op. */
            if (cfg->is_64 && nx_adj->op != MI_NOP && !nx_adj->is_volatile &&
                ld->op == MI_X64_LEA && ld->width == 8u && ld->op_count == 3u &&
                ld->ops[0].kind == MOP_PREG && ld->ops[1].kind == MOP_PREG &&
                ld->ops[2].kind == MOP_IMM) {
                MInst *nx = nx_adj;
                MPReg rD = ld->ops[0].u.preg;
                MPReg lbase = ld->ops[1].u.preg;
                int64_t ldisp = ld->ops[2].u.imm;
                if (rD != lbase) {
                    bool is_idx_mem = (nx->op == MI_X64_MOV_RM_IDX || nx->op == MI_X64_MOV_MR_IDX ||
                                       nx->op == MI_X64_MOVBE_RM_IDX || nx->op == MI_X64_MOVBE_MR_IDX ||
                                       nx->op == MI_X64_MOV_MI_IDX || nx->op == MI_X64_MOVX_RM_IDX ||
                                       nx->op == MI_X64_MOVX_MR_IDX || nx->op == MI_X64_ALU_RM_IDX ||
                                       nx->op == MI_X64_CMP_RM_IDX || nx->op == MI_X64_CMP_MI_IDX ||
                                       nx->op == MI_X64_TEST_MI_IDX || nx->op == MI_X64_FP_RM_IDX);
                    bool is_bd_mem  = (nx->op == MI_X64_MOV_RM || nx->op == MI_X64_MOV_MR ||
                                       nx->op == MI_X64_MOVBE_RM || nx->op == MI_X64_MOVBE_MR ||
                                       nx->op == MI_X64_MOV_MI || nx->op == MI_X64_MOVX_RM ||
                                       nx->op == MI_X64_MOVX_MR || nx->op == MI_X64_ALU_RM ||
                                       nx->op == MI_X64_ALU_MI || nx->op == MI_X64_CMP_RM ||
                                       nx->op == MI_X64_CMP_MI || nx->op == MI_X64_TEST_MI ||
                                       nx->op == MI_X64_FP_RM || nx->op == MI_X64_LEA);
                    bool is_3op_fp_bd  = (nx->op == MI_X64_FP_RM || nx->op == MI_X64_VFMADD213_RM);
                    bool is_3op_fp_idx = (nx->op == MI_X64_FP_RM_IDX || nx->op == MI_X64_VFMADD213_RM_IDX);
                    if (is_3op_fp_idx && nx->op_count == 5u &&
                        nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg == rD &&
                        nx->ops[3].kind == MOP_PREG && nx->ops[3].u.preg != rD &&
                        nx->ops[4].kind == MOP_IMM && pir_x86_fits_i32(ldisp + nx->ops[4].u.imm)) {
                        nx->ops[2] = mop_preg_use(lbase);
                        nx->ops[4] = mop_imm(ldisp + nx->ops[4].u.imm);
                        if (pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, rD, cfg)) {
                            ld->op = MI_NOP; ld->op_count = 0u;
                        }
                        changed = true;
                        j++;
                        continue;
                    }
                    if (is_3op_fp_bd && nx->op_count == 4u &&
                        nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg == rD &&
                        nx->ops[3].kind == MOP_IMM && pir_x86_fits_i32(ldisp + nx->ops[3].u.imm)) {
                        nx->ops[2] = mop_preg_use(lbase);
                        nx->ops[3] = mop_imm(ldisp + nx->ops[3].u.imm);
                        if (pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, rD, cfg)) {
                            ld->op = MI_NOP; ld->op_count = 0u;
                        }
                        changed = true;
                        j++;
                        continue;
                    }
                    if (is_idx_mem && nx->op_count == 4u &&
                        nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == rD &&
                        nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg != rD &&
                        nx->ops[3].kind == MOP_IMM && pir_x86_fits_i32(ldisp + nx->ops[3].u.imm)) {
                        bool op0_uses_rD = (nx->op == MI_X64_MOV_MR_IDX || nx->op == MI_X64_MOVBE_MR_IDX ||
                                            nx->op == MI_X64_ALU_RM_IDX || nx->op == MI_X64_CMP_RM_IDX) &&
                                           nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD;
                        nx->ops[1] = mop_preg_use(lbase);
                        nx->ops[3] = mop_imm(ldisp + nx->ops[3].u.imm);
                        if (!op0_uses_rD &&
                            (((nx->op == MI_X64_MOV_RM_IDX || nx->op == MI_X64_MOVBE_RM_IDX) &&
                              nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD &&
                              nx->width >= 4u) ||
                             pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, rD, cfg))) {
                            ld->op = MI_NOP; ld->op_count = 0u;
                        }
                        changed = true;
                        j++;
                        continue;
                    }
                    if (is_bd_mem && nx->op_count == 3u &&
                        nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == rD &&
                        nx->ops[2].kind == MOP_IMM && pir_x86_fits_i32(ldisp + nx->ops[2].u.imm)) {
                        bool op0_uses_rD = (nx->op == MI_X64_MOV_MR || nx->op == MI_X64_MOVBE_MR ||
                                            nx->op == MI_X64_ALU_RM || nx->op == MI_X64_CMP_RM) &&
                                           nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD;
                        nx->ops[1] = mop_preg_use(lbase);
                        nx->ops[2] = mop_imm(ldisp + nx->ops[2].u.imm);
                        if (!op0_uses_rD &&
                            (((nx->op == MI_X64_MOV_RM || nx->op == MI_X64_MOVBE_RM ||
                               nx->op == MI_X64_LEA) &&
                              nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD &&
                              nx->width >= 4u) ||
                             pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, rD, cfg))) {
                            ld->op = MI_NOP; ld->op_count = 0u;
                        }
                        changed = true;
                        j++;
                        continue;
                    }
                }
            }

            /* B2. Windowed GP load folding (k <= j + 4): ALU / LEA_IDX(add) / CMP / TEST / MOV_RR. */
            if ((ld->op == MI_X64_MOV_RM || ld->op == MI_X64_MOV_RM_IDX) &&
                ld->ops[0].kind == MOP_PREG &&
                ((ld->op == MI_X64_MOV_RM &&
                  (ld->ops[1].kind == MOP_PREG || (cfg->allow_rip_sym && ld->ops[1].kind == MOP_SYM)) &&
                  ld->ops[2].kind == MOP_IMM) ||
                 (ld->op == MI_X64_MOV_RM_IDX && ld->ops[1].kind == MOP_PREG &&
                  ld->ops[2].kind == MOP_PREG && ld->ops[3].kind == MOP_IMM))) {
                MPReg r_s = ld->ops[0].u.preg;
                bool is_idx = (ld->op == MI_X64_MOV_RM_IDX);
                uint8_t lw = ld->width;
                uint32_t steps = 0u;

                for (uint32_t k = j + 1u; k < len && steps < 4u; ++k) {
                    MInst *nx = &insts[k];
                    if (nx->op == MI_NOP) continue;
                    ++steps;
                    if (nx->is_volatile) break;

                    /* MOV_RM + TEST_RR(r_s, r_s) -> CMP_MI(width, 0, mem). */
                    if (nx->op == MI_X64_TEST_RR &&
                        (cfg->is_64 ? (nx->width <= lw && (nx->width == 1u || nx->width == 2u ||
                                                           nx->width == 4u || nx->width == 8u))
                                    : (!is_idx && lw == 4u && !ld->is_signed)) &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[0].u.preg == r_s && nx->ops[1].u.preg == r_s &&
                        pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                        uint8_t cmp_w = cfg->is_64 ? nx->width : 4u;
                        MInst fm = is_idx
                            ? minst_make_4(MI_X64_CMP_MI_IDX, cmp_w, nx->loc_idx,
                                mop_imm(0), ld->ops[1], ld->ops[2], ld->ops[3])
                            : minst_make_3(MI_X64_CMP_MI, cmp_w, nx->loc_idx,
                                mop_imm(0), ld->ops[1], ld->ops[2]);
                        fm.aux_width = ld->aux_width;
                        *nx = fm;
                        ld->op = MI_NOP; ld->op_count = 0u;
                        changed = true;
                        break;
                    }

                    /* (x86-64) MOV_RM/IDX + TEST_RI(r_s, imm) -> TEST_MI/IDX(width, imm, mem). */
                    if (cfg->allow_test_mi && nx->op == MI_X64_TEST_RI && !ld->is_signed &&
                        (lw == 1u || lw == 2u || lw == 4u || lw == 8u) &&
                        (nx->width == 1u || nx->width == 2u || nx->width == 4u || nx->width == 8u) &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                        nx->ops[1].kind == MOP_IMM &&
                        pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                        uint8_t tw = nx->width;
                        int64_t raw_imm = nx->ops[1].u.imm;
                        bool imm_valid = (tw < 8u) || pir_x86_fits_i32(raw_imm);
                        if (imm_valid) {
                            uint64_t umask = (tw == 1u) ? (uint64_t)(uint8_t)raw_imm
                                           : (tw == 2u) ? (uint64_t)(uint16_t)raw_imm
                                           : (tw == 4u) ? (uint64_t)(uint32_t)raw_imm
                                                        : (uint64_t)raw_imm;
                            if (lw < 8u) {
                                umask &= (UINT64_C(1) << (lw * 8u)) - 1u;
                            }
                            uint8_t fw = 0u;
                            int64_t fimm = 0;
                            bool eq_ne = pir_x86_flags_only_mask(insts, len, k, cfg->is_64, CC_EQ_NE);
                            if (umask <= 0x7Fu) {
                                fw = 1u; fimm = (int64_t)umask;
                            } else if (umask <= 0xFFu && (tw == 1u || eq_ne)) {
                                fw = 1u; fimm = (int64_t)(int8_t)umask;
                            } else if (lw == 2u && umask <= 0x7FFFu) {
                                fw = 2u; fimm = (int64_t)umask;
                            } else if (lw == 2u && umask <= 0xFFFFu && (tw == 2u || eq_ne)) {
                                fw = 2u; fimm = (int64_t)(int16_t)umask;
                            } else if (lw >= 4u && umask <= 0x7FFFFFFFu) {
                                fw = 4u; fimm = (int64_t)umask;
                            } else if (lw >= 4u && umask <= 0xFFFFFFFFu && (tw == 4u || eq_ne)) {
                                fw = 4u; fimm = (int64_t)(int32_t)umask;
                            } else if (lw == 8u && tw == 8u && pir_x86_fits_i32(raw_imm)) {
                                fw = 8u; fimm = raw_imm;
                            }
                            if (fw != 0u) {
                                MInst fm = is_idx
                                    ? minst_make_4(MI_X64_TEST_MI_IDX, fw, nx->loc_idx,
                                        mop_imm(fimm), ld->ops[1], ld->ops[2], ld->ops[3])
                                    : minst_make_3(MI_X64_TEST_MI, fw, nx->loc_idx,
                                        mop_imm(fimm), ld->ops[1], ld->ops[2]);
                                fm.aux_width = ld->aux_width;
                                *nx = fm;
                                ld->op = MI_NOP; ld->op_count = 0u;
                                changed = true;
                                break;
                            }
                        }
                    }

                    /* (x86-64) MOV_RM/IDX(i8/i16) + CMP_RI(r_s, imm) -> CMP_MI/IDX(byte/word, imm). */
                    if (cfg->is_64 && (lw == 1u || lw == 2u) && nx->op == MI_X64_CMP_RI &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                        nx->ops[1].kind == MOP_IMM &&
                        pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                        int64_t cimm = nx->ops[1].u.imm;
                        bool w_match = !ld->is_signed
                            ? (nx->width == lw || nx->width == 4u || nx->width == 8u)
                            : (nx->width == lw || nx->width == 4u ||
                               (ld->aux_lane2 == 8u && nx->width == 8u));
                        bool ok_cmp = false;
                        int64_t fimm = cimm;
                        if (w_match && !ld->is_signed) {
                            int64_t umax = (lw == 1u) ? 255 : 65535;
                            if (cimm >= 0 && cimm <= umax &&
                                (nx->width == lw ||
                                 pir_x86_flags_only_mask(insts, len, k, true, CC_EQ_U))) {
                                ok_cmp = true;
                                fimm = (lw == 1u) ? (int64_t)(int8_t)cimm : (int64_t)(int16_t)cimm;
                            }
                        } else if (w_match && ld->is_signed) {
                            int64_t smin = (lw == 1u) ? -128 : -32768;
                            int64_t smax = (lw == 1u) ?  127 :  32767;
                            if (cimm >= smin && cimm <= smax &&
                                (nx->width == lw ||
                                 pir_x86_flags_only_mask(insts, len, k, true, CC_CMP))) {
                                ok_cmp = true;
                                fimm = cimm;
                            }
                        }
                        if (ok_cmp) {
                            MInst fm = is_idx
                                ? minst_make_4(MI_X64_CMP_MI_IDX, lw, nx->loc_idx,
                                    mop_imm(fimm), ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_3(MI_X64_CMP_MI, lw, nx->loc_idx,
                                    mop_imm(fimm), ld->ops[1], ld->ops[2]);
                            fm.aux_width = ld->aux_width;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                    }

                    /* (x86-64) MOV_RM(r_s, mem) + MOV_RR(dst, r_s) -> MOV_RM(dst, mem). */
                    if (cfg->is_64 && nx->op == MI_X64_MOV_RR &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s &&
                        ((lw == 8u && nx->width == 8u) ||
                         (lw <= 4u && ld->aux_lane2 != 8u && nx->width == 4u) ||
                         (lw <= 4u && ld->aux_lane2 == 8u && nx->width == 8u)) &&
                        pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                        MInst fm = *ld;
                        fm.ops[0]  = mop_preg_def(nx->ops[0].u.preg);
                        fm.loc_idx = nx->loc_idx;
                        *nx = fm;
                        ld->op = MI_NOP; ld->op_count = 0u;
                        changed = true;
                        break;
                    }

                    if ((lw == 4u || (cfg->is_64 && (lw == 1u || lw == 2u || lw == 8u))) &&
                        !ld->is_signed) {
                        if (pir_x86_is_foldable_alu_rr(nx->op) && nx->width == lw &&
                            !(lw == 1u && nx->op == MI_X64_IMUL_RR) &&
                            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                            nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s &&
                            pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                            MInst fm = is_idx
                                ? minst_make_4(MI_X64_ALU_RM_IDX, lw, nx->loc_idx,
                                    nx->ops[0], ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_3(MI_X64_ALU_RM, lw, nx->loc_idx,
                                    nx->ops[0], ld->ops[1], ld->ops[2]);
                            fm.aux_id    = (uint32_t)nx->op;
                            fm.aux_width = ld->aux_width;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                        /* (x86-64) MOV_RM + LEA_IDX(dst, dst, r_s, scale=1, disp=0) -> ADD dst, [mem]. */
                        if (cfg->is_64 && (lw == 4u || lw == 8u) &&
                            nx->op == MI_X64_LEA_IDX && nx->op_count == 4u &&
                            nx->width == lw && nx->aux_width == 0u &&
                            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                            nx->ops[2].kind == MOP_PREG && nx->ops[3].kind == MOP_IMM &&
                            nx->ops[3].u.imm == 0 && nx->ops[0].u.preg != r_s &&
                            ((nx->ops[0].u.preg == nx->ops[1].u.preg && nx->ops[2].u.preg == r_s) ||
                             (nx->ops[0].u.preg == nx->ops[2].u.preg && nx->ops[1].u.preg == r_s)) &&
                            pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg) &&
                            pir_x86_flags_dead_after_in_blk(insts, len, k, true)) {
                            MInst fm = is_idx
                                ? minst_make_4(MI_X64_ALU_RM_IDX, lw, nx->loc_idx,
                                    mop_preg_defuse(nx->ops[0].u.preg), ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_3(MI_X64_ALU_RM, lw, nx->loc_idx,
                                    mop_preg_defuse(nx->ops[0].u.preg), ld->ops[1], ld->ops[2]);
                            fm.aux_id    = (uint32_t)MI_X64_ADD_RR;
                            fm.aux_width = ld->aux_width;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                        if (nx->op == MI_X64_CMP_RR && nx->width == lw &&
                            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                            ((nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s) ||
                             (nx->ops[0].u.preg == r_s && nx->ops[1].u.preg != r_s)) &&
                            pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                            bool mem_lhs = (nx->ops[0].u.preg == r_s);
                            MOperand reg_op = mem_lhs ? nx->ops[1] : nx->ops[0];
                            MInst fm = is_idx
                                ? minst_make_4(MI_X64_CMP_RM_IDX, lw, nx->loc_idx,
                                    reg_op, ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_3(MI_X64_CMP_RM, lw, nx->loc_idx,
                                    reg_op, ld->ops[1], ld->ops[2]);
                            fm.aux_id    = mem_lhs ? 1u : 0u;
                            fm.aux_width = ld->aux_width;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                        if ((lw == 4u || (cfg->is_64 && lw == 8u)) &&
                            (!is_idx || cfg->is_64) && nx->op == MI_X64_CMP_RI && nx->width == lw &&
                            nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                            nx->ops[1].kind == MOP_IMM &&
                            (!cfg->is_64 || pir_x86_fits_i32(nx->ops[1].u.imm)) &&
                            pir_x86_gp_dead_after_in_blk(insts, len, k, r_s, cfg)) {
                            MInst fm = is_idx
                                ? minst_make_4(MI_X64_CMP_MI_IDX, lw, nx->loc_idx,
                                    nx->ops[1], ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_3(MI_X64_CMP_MI, lw, nx->loc_idx,
                                    nx->ops[1], ld->ops[1], ld->ops[2]);
                            fm.aux_width = ld->aux_width;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                    }

                    if (!pir_x86_can_skip_over_for_load(nx, ld, r_s, cfg)) break;
                }
                continue;
            }

            /* B3. (x86-64) Scratch copy / immediate-store folding. */
            if (cfg->is_64 && nx_adj->op != MI_NOP && !nx_adj->is_volatile &&
                ld->op == MI_X64_MOV_RI && (ld->width == 4u || ld->width == 8u) &&
                ld->ops[0].kind == MOP_PREG && ld->ops[1].kind == MOP_IMM) {
                MInst *nx = nx_adj;
                MPReg r_s = ld->ops[0].u.preg;
                int64_t imm = ld->ops[1].u.imm;
                if (nx->op == MI_X64_MOV_RR && nx->width == ld->width &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s &&
                    pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, r_s, cfg)) {
                    ld->ops[0] = mop_preg_def(nx->ops[0].u.preg);
                    nx->op = MI_NOP; nx->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }
                if ((nx->op == MI_X64_MOV_MR || nx->op == MI_X64_MOV_MR_IDX) &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                    !(nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == r_s) &&
                    !(nx->op == MI_X64_MOV_MR_IDX && nx->ops[2].kind == MOP_PREG &&
                      nx->ops[2].u.preg == r_s) &&
                    pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, r_s, cfg)) {
                    bool imm_ok = false;
                    int64_t simm = imm;
                    if (nx->width == 8u) {
                        imm_ok = (ld->width == 8u) ? pir_x86_fits_i32(imm)
                                                   : (imm >= 0 && imm <= INT32_MAX);
                    } else if (nx->width == 4u) {
                        imm_ok = true; simm = (int64_t)(int32_t)imm;
                    } else if (nx->width == 2u) {
                        imm_ok = true; simm = (int64_t)(int16_t)imm;
                    } else if (nx->width == 1u) {
                        imm_ok = true; simm = (int64_t)(int8_t)imm;
                    }
                    if (imm_ok) {
                        MInst fm = (nx->op == MI_X64_MOV_MR_IDX)
                            ? minst_make_4(MI_X64_MOV_MI_IDX, nx->width, nx->loc_idx,
                                mop_imm(simm), nx->ops[1], nx->ops[2], nx->ops[3])
                            : minst_make_3(MI_X64_MOV_MI, nx->width, nx->loc_idx,
                                mop_imm(simm), nx->ops[1], nx->ops[2]);
                        fm.aux_width = nx->aux_width;
                        *ld = fm;
                        nx->op = MI_NOP; nx->op_count = 0u;
                        changed = true;
                        j++;
                        continue;
                    }
                }
            }
            if (cfg->is_64 && nx_adj->op != MI_NOP && !nx_adj->is_volatile &&
                ld->op == MI_X64_MOV_RR &&
                ld->ops[0].kind == MOP_PREG && ld->ops[1].kind == MOP_PREG) {
                MInst *nx = nx_adj;
                MPReg r_s = ld->ops[0].u.preg;
                MPReg src = ld->ops[1].u.preg;
                if ((nx->op == MI_X64_MOV_MR || nx->op == MI_X64_MOV_MR_IDX) &&
                    (ld->width == 8u || nx->width <= 4u) &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                    !(nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == r_s) &&
                    !(nx->op == MI_X64_MOV_MR_IDX && nx->ops[2].kind == MOP_PREG &&
                      nx->ops[2].u.preg == r_s) &&
                    pir_x86_gp_dead_after_in_blk(insts, len, j + 1u, r_s, cfg)) {
                    nx->ops[0] = mop_preg_use(src);
                    ld->op = MI_NOP; ld->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }
            }

            /* B4. Windowed FP/vector load + arithmetic/compare/FMA3 folding (k <= j + 4). */
            if ((ld->op == MI_X64_MOVX_RM || ld->op == MI_X64_MOVX_RM_IDX) &&
                (!cfg->is_64 || ld->aux_lane2 == 0u) && ld->ops[0].kind == MOP_PREG &&
                ((ld->op == MI_X64_MOVX_RM &&
                  (ld->ops[1].kind == MOP_PREG || (cfg->allow_rip_sym && ld->ops[1].kind == MOP_SYM)) &&
                  ld->ops[2].kind == MOP_IMM) ||
                 (ld->op == MI_X64_MOVX_RM_IDX && ld->ops[1].kind == MOP_PREG &&
                  ld->ops[2].kind == MOP_PREG && ld->ops[3].kind == MOP_IMM))) {
                MPReg x_s = ld->ops[0].u.preg;
                bool is_idx = (ld->op == MI_X64_MOVX_RM_IDX);
                bool vec_vex_w = cfg->is_64 &&
                                 ((cfg->use_vex && (ld->width == 16u || ld->width == 32u)) ||
                                  (cfg->use_avx512 && ld->width == 64u));
                uint32_t steps = 0u;

                for (uint32_t k = j + 1u; k < len && steps < 4u; ++k) {
                    MInst *nx = &insts[k];
                    if (nx->op == MI_NOP) continue;
                    ++steps;
                    if (nx->is_volatile) break;

                    /* (x86-64) MOVX_RM(x_s, mem) + MOVX_RR(dst, x_s) -> MOVX_RM(dst, mem). */
                    if (cfg->is_64 && nx->op == MI_X64_MOVX_RR &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[1].u.preg == x_s && nx->ops[0].u.preg != x_s &&
                        (nx->width == ld->width || (ld->width <= 16u && nx->width <= 16u)) &&
                        pir_x86_xmm_dead_after_in_blk(insts, len, k, x_s, cfg)) {
                        MInst fm = *ld;
                        fm.ops[0]  = mop_preg_def(nx->ops[0].u.preg);
                        fm.loc_idx = nx->loc_idx;
                        *nx = fm;
                        ld->op = MI_NOP; ld->op_count = 0u;
                        changed = true;
                        break;
                    }

                    bool fp_w_ok = (ld->width == 4u || ld->width == 8u) ||
                                   (vec_vex_w && nx->width == ld->width);
                    if (fp_w_ok &&
                        pir_x86_is_foldable_fp_rr(nx->op, ld->width, cfg->use_vex, cfg->use_avx512) &&
                        (!cfg->is_64 || nx->op_count == 2u) &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[1].u.preg == x_s && nx->ops[0].u.preg != x_s &&
                        pir_x86_xmm_dead_after_in_blk(insts, len, k, x_s, cfg)) {
                        MInst fm = is_idx
                            ? minst_make_4(MI_X64_FP_RM_IDX, ld->width, nx->loc_idx,
                                nx->ops[0], ld->ops[1], ld->ops[2], ld->ops[3])
                            : minst_make_3(MI_X64_FP_RM, ld->width, nx->loc_idx,
                                nx->ops[0], ld->ops[1], ld->ops[2]);
                        fm.aux_id    = (uint32_t)nx->op;
                        fm.aux_width = ld->aux_width;
                        *nx = fm;
                        ld->op = MI_NOP; ld->op_count = 0u;
                        changed = true;
                        break;
                    }
                    if (cfg->is_64 && fp_w_ok &&
                        pir_x86_is_foldable_fp_rr(nx->op, ld->width, cfg->use_vex, cfg->use_avx512) &&
                        nx->op_count == 3u &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[2].kind == MOP_PREG) {
                        bool match_rhs = (nx->ops[2].u.preg == x_s && nx->ops[1].u.preg != x_s);
                        bool match_lhs = (!match_rhs && pir_x86_is_comm_fp_or_vec(nx->op) &&
                                          nx->ops[1].u.preg == x_s && nx->ops[2].u.preg != x_s);
                        if ((match_rhs || match_lhs) &&
                            (nx->ops[0].u.preg == x_s ||
                             pir_x86_xmm_dead_after_in_blk(insts, len, k, x_s, cfg))) {
                            MOperand src1_op = match_rhs ? nx->ops[1] : nx->ops[2];
                            MInst fm = is_idx
                                ? minst_make_5(MI_X64_FP_RM_IDX, ld->width, nx->loc_idx,
                                    nx->ops[0], src1_op, ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_4(MI_X64_FP_RM, ld->width, nx->loc_idx,
                                    nx->ops[0], src1_op, ld->ops[1], ld->ops[2]);
                            fm.aux_id    = (uint32_t)nx->op;
                            fm.aux_width = ld->aux_width;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                    }
                    if (cfg->is_64 && nx->op == MI_X64_VFMADD213 && nx->op_count == 3u &&
                        nx->width == ld->width &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[2].kind == MOP_PREG && nx->ops[0].u.preg != x_s) {
                        bool match_s2 = (nx->ops[2].u.preg == x_s && nx->ops[1].u.preg != x_s);
                        bool match_s1 = (!match_s2 && nx->ops[1].u.preg == x_s && nx->ops[2].u.preg != x_s);
                        if ((match_s2 || match_s1) &&
                            pir_x86_xmm_dead_after_in_blk(insts, len, k, x_s, cfg)) {
                            MOperand src1_op = match_s2 ? nx->ops[1] : nx->ops[2];
                            MInst fm = is_idx
                                ? minst_make_5(MI_X64_VFMADD213_RM_IDX, nx->width, nx->loc_idx,
                                    nx->ops[0], src1_op, ld->ops[1], ld->ops[2], ld->ops[3])
                                : minst_make_4(MI_X64_VFMADD213_RM, nx->width, nx->loc_idx,
                                    nx->ops[0], src1_op, ld->ops[1], ld->ops[2]);
                            fm.aux_id    = match_s2 ? nx->aux_id : pir_x86_fma_swap_s1_s2_aux(nx->aux_id);
                            fm.aux_width = nx->aux_width;
                            fm.aux_lane2 = is_idx ? ld->aux_width : 0u;
                            *nx = fm;
                            ld->op = MI_NOP; ld->op_count = 0u;
                            changed = true;
                            break;
                        }
                    }

                    if (!pir_x86_can_skip_over_for_load(nx, ld, x_s, cfg)) break;
                }
            }
        }

        w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            if (insts[j].op != MI_NOP) insts[w++] = insts[j];
        }
        len = w;
        blk->insts.len = len;
        if (!changed) break;
    }

    /* C. Post-RA LEA -> ADD/SUB (+ TEST/CMP(0) fusion) & zero-idiom cleanup. */
    bool any_c_nop = false;
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *mi = &insts[j];
        if (mi->op == MI_NOP || mi->is_volatile) continue;

        /* C1. (x86-64) Zero-idiom: replace `mov reg, 0` with `xor reg32, reg32` when flags are dead. */
        if (cfg->is_64 && mi->op == MI_X64_MOV_RI && (mi->width == 4u || mi->width == 8u) &&
            mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_IMM &&
            mi->ops[1].u.imm == 0 && pir_x86_flags_dead_after_in_blk(insts, len, j, true)) {
            MPReg d = mi->ops[0].u.preg;
            *mi = minst_make_2(MI_X64_XOR_RR, 4u, mi->loc_idx,
                               mop_preg_defuse(d), mop_preg_use(d));
            continue;
        }

        /* C2. `lea r, [r + disp]` -> `add r, disp` / `sub r, -disp` (+ fuse trailing test/cmp 0). */
        if (mi->op == MI_X64_LEA && mi->aux_id == 0u && mi->op_count == 3u &&
            (mi->width == 4u || (cfg->is_64 && mi->width == 8u)) &&
            mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_PREG &&
            mi->ops[2].kind == MOP_IMM &&
            mi->ops[0].u.preg == mi->ops[1].u.preg &&
            mi->ops[2].u.imm != 0 && pir_x86_fits_i32(mi->ops[2].u.imm)) {
            MPReg dst = mi->ops[0].u.preg;
            int64_t disp = mi->ops[2].u.imm;
            MOpcode alu_op;
            int64_t alu_imm;
            if ((disp < 0 && disp >= -127) ||
                (disp < 0 && disp != INT32_MIN && !pir_x86_fits_i8(disp))) {
                alu_op  = MI_X64_SUB_RI;
                alu_imm = -disp;
            } else if (disp == 128) {
                alu_op  = MI_X64_SUB_RI;
                alu_imm = -128;
            } else {
                alu_op  = MI_X64_ADD_RI;
                alu_imm = disp;
            }
            bool fused_tst = false;
            if (j + 1u < len) {
                MInst *nx = &insts[j + 1u];
                bool is_test_self = (nx->op == MI_X64_TEST_RR && nx->width == mi->width &&
                                     nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                                     nx->ops[0].u.preg == dst && nx->ops[1].u.preg == dst);
                bool is_cmp_zero  = (nx->op == MI_X64_CMP_RI && nx->width == mi->width &&
                                     nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == dst &&
                                     nx->ops[1].kind == MOP_IMM && nx->ops[1].u.imm == 0);
                if ((is_test_self || is_cmp_zero) && !nx->is_volatile &&
                    pir_x86_flags_only_mask(insts, len, j + 1u, cfg->is_64, CC_ZF_SF)) {
                    *mi = minst_make_2(alu_op, mi->width, mi->loc_idx,
                                       mop_preg_defuse(dst), mop_imm(alu_imm));
                    nx->op = MI_NOP; nx->op_count = 0u;
                    any_c_nop = true;
                    fused_tst = true;
                }
            }
            if (!fused_tst && pir_x86_flags_dead_after_in_blk(insts, len, j, cfg->is_64)) {
                *mi = minst_make_2(alu_op, mi->width, mi->loc_idx,
                                   mop_preg_defuse(dst), mop_imm(alu_imm));
            }
            continue;
        }

        /* C3. `lea r, [r + s]` (scale==1, disp==0) -> `add r, s` (+ fuse trailing test/cmp 0). */
        if (mi->op == MI_X64_LEA_IDX && mi->op_count == 4u && mi->aux_width == 0u &&
            (mi->width == 4u || (cfg->is_64 && mi->width == 8u)) &&
            mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_PREG &&
            mi->ops[2].kind == MOP_PREG && mi->ops[3].kind == MOP_IMM &&
            mi->ops[3].u.imm == 0 &&
            (mi->ops[0].u.preg == mi->ops[1].u.preg || mi->ops[0].u.preg == mi->ops[2].u.preg)) {
            MPReg dst   = mi->ops[0].u.preg;
            MPReg other = (dst == mi->ops[1].u.preg) ? mi->ops[2].u.preg : mi->ops[1].u.preg;
            bool fused_tst = false;
            if (j + 1u < len) {
                MInst *nx = &insts[j + 1u];
                bool is_test_self = (nx->op == MI_X64_TEST_RR && nx->width == mi->width &&
                                     nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                                     nx->ops[0].u.preg == dst && nx->ops[1].u.preg == dst);
                bool is_cmp_zero  = (nx->op == MI_X64_CMP_RI && nx->width == mi->width &&
                                     nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == dst &&
                                     nx->ops[1].kind == MOP_IMM && nx->ops[1].u.imm == 0);
                if ((is_test_self || is_cmp_zero) && !nx->is_volatile &&
                    pir_x86_flags_only_mask(insts, len, j + 1u, cfg->is_64, CC_ZF_SF)) {
                    *mi = minst_make_2(MI_X64_ADD_RR, mi->width, mi->loc_idx,
                                       mop_preg_defuse(dst), mop_preg_use(other));
                    nx->op = MI_NOP; nx->op_count = 0u;
                    any_c_nop = true;
                    fused_tst = true;
                }
            }
            if (!fused_tst && pir_x86_flags_dead_after_in_blk(insts, len, j, cfg->is_64)) {
                *mi = minst_make_2(MI_X64_ADD_RR, mi->width, mi->loc_idx,
                                   mop_preg_defuse(dst), mop_preg_use(other));
            }
        }
    }
    if (any_c_nop) {
        w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            if (insts[j].op != MI_NOP) insts[w++] = insts[j];
        }
        blk->insts.len = w;
    }
}

static inline bool pir_x86_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND ||
           ins->op == MI_X64_RET || ins->op == MI_X64_TAIL_JMP ||
           ins->op == MI_X64_TAIL_JMP_IND || ins->op == MI_X64_UD2 ||
           ins->op == MI_X64_TLS_ADDR;
}

static inline bool pir_x86_td_forbid_guard(const MInst *ins) {
    return pir_x86_td_forbid_disp(ins) ||
           ins->op == MI_X64_UCOMISS || ins->op == MI_X64_UCOMISD ||
           ins->op == MI_X64_FP_RM || ins->op == MI_X64_FP_RM_IDX;
}

static inline bool pir_x86_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if (ins->op == MI_X64_JCC && ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 1u;
        return true;
    }
    return false;
}

static inline void pir_x86_td_invert_cond_br(MInst *ins) {
    ins->ops[0] = mop_cond(pir_asm_invert_cond(ins->ops[0].u.cond));
}

#endif /* PIR_BACKEND_X86_COMMON_H */
