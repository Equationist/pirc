/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) ELF Assembly Emitter.
 *
 * Emits unified Thumb-2 syntax (.syntax unified, .thumb, .thumb_func) compatible with
 * LLVM-MC (clang --target=thumbv7em-none-eabihf / thumbv7m-none-eabi) and GNU as.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/thumb2/thumb2_common.h"
#include "target/target.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    bool           *blk_skip;
    uint32_t        cur_blk;
    uint32_t        local_lbl_seq;
    bool            r12_valid;
    uint32_t        r12_val;
} T2AsmCtx;

static const char *gp_name(MPReg r) {
    return pir_asm_arm32_gp_name(t2_reg_num(r));
}

static inline uint32_t t2_s_reg(MPReg r) {
    if (r >= 48u) return (uint32_t)(r - 48u) * 2u + 1u;
    return t2_s_lo(r);
}

static const char *t2_shift_name(uint32_t sh_op) {
    switch (sh_op) {
        case 1u: return "lsl";
        case 2u: return "lsr";
        case 3u: return "asr";
        case 4u: return "ror";
        default: return NULL;
    }
}

static bool t2_is_lo(MPReg r) {
    return t2_reg_num(r) <= 7u;
}

static MPReg pick_tmp(MPReg avoid1, MPReg avoid2) {
    if (T2_R12 != avoid1 && T2_R12 != avoid2) return T2_R12;
    if (T2_R11 != avoid1 && T2_R11 != avoid2) return T2_R11;
    abort();
}

static const char *t2_vfp_imm_str(uint64_t bits, bool is64) {
    if (!is64) {
        switch ((uint32_t)(bits & 0xFFFFFFFFu)) {
            case 0x3F800000u: return "1.0";
            case 0xBF800000u: return "-1.0";
            case 0x40000000u: return "2.0";
            case 0xC0000000u: return "-2.0";
            case 0x3F000000u: return "0.5";
            case 0xBF000000u: return "-0.5";
            case 0x40400000u: return "3.0";
            case 0xC0400000u: return "-3.0";
            case 0x40800000u: return "4.0";
            case 0xC0800000u: return "-4.0";
            case 0x3E800000u: return "0.25";
            case 0xBE800000u: return "-0.25";
            default: return NULL;
        }
    }
    switch (bits) {
        case UINT64_C(0x3FF0000000000000): return "1.0";
        case UINT64_C(0xBFF0000000000000): return "-1.0";
        case UINT64_C(0x4000000000000000): return "2.0";
        case UINT64_C(0xC000000000000000): return "-2.0";
        case UINT64_C(0x3FE0000000000000): return "0.5";
        case UINT64_C(0xBFE0000000000000): return "-0.5";
        case UINT64_C(0x4008000000000000): return "3.0";
        case UINT64_C(0xC008000000000000): return "-3.0";
        case UINT64_C(0x4010000000000000): return "4.0";
        case UINT64_C(0xC010000000000000): return "-4.0";
        case UINT64_C(0x3FD0000000000000): return "0.25";
        case UINT64_C(0xBFD0000000000000): return "-0.25";
        default: return NULL;
    }
}

static uint32_t redir_blk(const T2AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_li32(FILE *out, MPReg dst, uint32_t val) {
    const char *d = gp_name(dst);
    if (val <= 255u && t2_is_lo(dst)) {
        fprintf(out, "\tmovs %s, #%u\n", d, (unsigned)val);
        return;
    }
    if (t2_is_mod_imm(val)) {
        fprintf(out, "\tmov.w %s, #%u\n", d, (unsigned)val);
        return;
    }
    if (t2_is_mod_imm(~val)) {
        fprintf(out, "\tmvn.w %s, #%u\n", d, (unsigned)(~val));
        return;
    }
    uint16_t lo = (uint16_t)(val & 0xFFFFu);
    uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
    fprintf(out, "\tmovw %s, #%u\n", d, (unsigned)lo);
    if (hi != 0u) {
        fprintf(out, "\tmovt %s, #%u\n", d, (unsigned)hi);
    }
}

static void emit_li32_cached(T2AsmCtx *ctx, MPReg dst, uint32_t val) {
    FILE *out = ctx->base.out;
    if (dst == T2_R12) {
        if (ctx->r12_valid && ctx->r12_val == val) {
            return;
        }
        if (ctx->r12_valid && !t2_is_mod_imm(val) && !t2_is_mod_imm(~val) &&
            (ctx->r12_val & 0xFFFFu) == (val & 0xFFFFu)) {
            uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
            fprintf(out, "\tmovt r12, #%u\n", (unsigned)hi);
            ctx->r12_val = val;
            return;
        }
        emit_li32(out, T2_R12, val);
        ctx->r12_valid = true;
        ctx->r12_val   = val;
        return;
    }
    emit_li32(out, dst, val);
}

static void emit_tst_imm32(T2AsmCtx *ctx, MPReg lhs, uint32_t imm) {
    FILE *out = ctx->base.out;
    if (t2_is_mod_imm(imm)) {
        fprintf(out, "\ttst.w %s, #%u\n", gp_name(lhs), (unsigned)imm);
    } else {
        MPReg tmp = pick_tmp(lhs, lhs);
        emit_li32_cached(ctx, tmp, imm);
        fprintf(out, "\ttst.w %s, %s\n", gp_name(lhs), gp_name(tmp));
    }
}

static void emit_cmp_imm32(FILE *out, MPReg lhs, uint32_t imm) {
    if (t2_is_mod_imm(imm)) {
        fprintf(out, "\tcmp %s, #%u\n", gp_name(lhs), (unsigned)imm);
    } else if (imm != 0u && t2_is_mod_imm(0u - imm)) {
        fprintf(out, "\tcmn.w %s, #%u\n", gp_name(lhs), (unsigned)(0u - imm));
    } else {
        MPReg tmp = pick_tmp(lhs, lhs);
        emit_li32(out, tmp, imm);
        fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(tmp));
    }
}

static void emit_add_imm32(FILE *out, MPReg dst, MPReg src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) fprintf(out, "\tmov %s, %s\n", gp_name(dst), gp_name(src));
        return;
    }
    if (dst == T2_SP && src == T2_SP) {
        if (s32 > 0 && s32 <= 508 && (s32 & 3) == 0) {
            fprintf(out, "\tadd sp, #%d\n", s32);
            return;
        }
        if (s32 < 0 && s32 >= -508 && ((-s32) & 3) == 0) {
            fprintf(out, "\tsub sp, #%d\n", -s32);
            return;
        }
    }
    if (src == T2_SP && t2_is_lo(dst) && s32 > 0 && s32 <= 1020 && (s32 & 3) == 0) {
        fprintf(out, "\tadd %s, sp, #%d\n", gp_name(dst), s32);
        return;
    }
    if (t2_is_lo(dst) && t2_is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            fprintf(out, "\tadds %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            fprintf(out, "\tsubs %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            fprintf(out, "\tadds %s, #%d\n", gp_name(dst), s32);
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            fprintf(out, "\tsubs %s, #%d\n", gp_name(dst), -s32);
            return;
        }
    }
    if (s32 > 0 && s32 <= 4095) {
        fprintf(out, "\taddw %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
        return;
    }
    if (s32 < 0 && s32 >= -4095) {
        fprintf(out, "\tsubw %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
        return;
    }
    if (s32 > 0 && t2_is_mod_imm((uint32_t)s32)) {
        fprintf(out, "\tadd.w %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)(uint32_t)s32);
        return;
    }
    if (s32 < 0) {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        if (t2_is_mod_imm(mag)) {
            fprintf(out, "\tsub.w %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)mag);
            return;
        }
    }
    if (dst != src && dst != T2_SP) {
        emit_li32(out, dst, (uint32_t)s32);
        fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(dst));
        return;
    }
    MPReg tmp = pick_tmp(dst, src);
    emit_li32(out, tmp, (uint32_t)s32);
    fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(dst), gp_name(src), gp_name(tmp));
}

static bool t2_can_emit_adds_subs_imm32(MPReg dst, MPReg src, int32_t s32) {
    if (dst == T2_SP || src == T2_SP || dst == T2_PC || src == T2_PC) return false;
    if (s32 == 0 || s32 == INT32_MIN) return false;
    if (t2_is_lo(dst) && t2_is_lo(src) && s32 >= -7 && s32 <= 7) return true;
    if (dst == src && t2_is_lo(dst) && s32 >= -255 && s32 <= 255) return true;
    uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
    return t2_is_mod_imm(mag);
}

static void t2_emit_adds_subs_imm32(FILE *out, MPReg dst, MPReg src, int32_t s32) {
    if (t2_is_lo(dst) && t2_is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            fprintf(out, "\tadds %s, %s, #%d\n", gp_name(dst), gp_name(src), s32);
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            fprintf(out, "\tsubs %s, %s, #%d\n", gp_name(dst), gp_name(src), -s32);
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            fprintf(out, "\tadds %s, #%d\n", gp_name(dst), s32);
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            fprintf(out, "\tsubs %s, #%d\n", gp_name(dst), -s32);
            return;
        }
    }
    if (s32 > 0) {
        fprintf(out, "\tadds.w %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)(uint32_t)s32);
    } else {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        fprintf(out, "\tsubs.w %s, %s, #%u\n", gp_name(dst), gp_name(src), (unsigned)mag);
    }
}

/* Emit flag-setting adds/subs for MI_T2_ADD/MI_T2_SUB aux_id==8 (overflow ops).
 * Always uses 32-bit adds.w/subs.w for imm==0 so C and V flags are updated (16-bit
 * `adds rd, rn, #0` aliases `movs` which leaves C/V untouched). */
static void t2_emit_ovf_alu(FILE *out, const MInst *ins) {
    bool is_add = (ins->op == MI_T2_ADD);
    const char *mn = is_add ? "adds" : "subs";
    MPReg d = ins->ops[0].u.preg, a = ins->ops[2].u.preg;
    if (ins->ops[3].kind == MOP_IMM) {
        uint32_t imm = (uint32_t)ins->ops[3].u.imm;
        if (imm >= 1u && imm <= 7u && t2_is_lo(d) && t2_is_lo(a)) {
            fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(a), (unsigned)imm);
        } else if (imm >= 1u && imm <= 255u && t2_is_lo(d) && d == a) {
            fprintf(out, "\t%s %s, #%u\n", mn, gp_name(d), (unsigned)imm);
        } else {
            fprintf(out, "\t%s.w %s, %s, #%u\n", mn, gp_name(d), gp_name(a), (unsigned)imm);
        }
    } else {
        MPReg b = ins->ops[3].u.preg;
        if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
            fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(a), gp_name(b));
        } else {
            fprintf(out, "\t%s.w %s, %s, %s\n", mn, gp_name(d), gp_name(a), gp_name(b));
        }
    }
}

static MCond t2_ovf_alu_cond(const MInst *ins) {
    if (ins->is_signed) return MCOND_VS;
    return (ins->op == MI_T2_ADD) ? MCOND_CS : MCOND_CC;
}

static uint64_t t2_inst_max_bytes(const MFunc *mf, const MInst *mi) {
    switch ((unsigned)mi->op) {
        case MI_NOP:
            return 0u;
        case MI_T2_MOV: case MI_T2_NEG:
        case MI_T2_MUL: case MI_T2_MLA: case MI_T2_MLS: case MI_T2_MUL_WIDE:
        case MI_T2_DIV: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT: case MI_T2_LD_IDX: case MI_T2_ST_IDX:
        case MI_T2_PUSH: case MI_T2_POP: case MI_T2_VPUSH: case MI_T2_VPOP:
        case MI_T2_VMOV_F: case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G: case MI_T2_UNPACK_S:
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV: case MI_T2_FMADD:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_FSQRT: case MI_T2_FCVT_F2F:
        case MI_T2_DMB: case MI_T2_B: case MI_T2_CALL:
        case MI_T2_RET: case MI_T2_TRAP:
            return 4u;
        case MI_T2_ADD: case MI_T2_SUB:
            return (mi->aux_id == 8u) ? 16u : (mi->aux_id == 6u) ? 8u : 4u;
        case MI_T2_LI: {
            uint32_t v = (uint32_t)mi->ops[1].u.imm;
            return (t2_is_mod_imm(v) || t2_is_mod_imm(~v)) ? 4u : 8u;
        }
        case MI_T2_BC:
            return (mi->aux_id != 0u) ? 16u : 8u;
        case MI_T2_SYM_ADDR: {
            if (mi->ops[1].u.sym.is_tls) return 36u;
            int64_t off = mi->ops[1].u.sym.offset;
            return (off >= -32768 && off <= 32767) ? 8u : 20u;
        }
        case MI_T2_BR_Z: case MI_T2_BR_NZ: case MI_T2_CALL_IND:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I: case MI_T2_ATOMIC_LD:
            return 8u;
        case MI_T2_LD: {
            int64_t disp = mi->ops[2].u.imm;
            return (disp >= -255 && disp <= 4095) ? 4u : 16u;
        }
        case MI_T2_ST: {
            int64_t disp = mi->ops[2].u.imm;
            return (disp >= -255 && disp <= 4095) ? 4u : 24u;
        }
        case MI_T2_ADDI: {
            if (mi->aux_id == 1u) return 4u;
            int32_t s32 = (int32_t)mi->ops[2].u.imm;
            if (s32 >= -4095 && s32 <= 4095) return 4u;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            return t2_is_mod_imm(mag) ? 4u : 12u;
        }
        case MI_T2_ADJ_SP: {
            int32_t s32 = (int32_t)mi->ops[0].u.imm;
            return (s32 >= -4095 && s32 <= 4095) ? 4u : 12u;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            uint32_t imm = (uint32_t)mi->ops[2].u.imm;
            if (t2_is_mod_imm(imm)) return 4u;
            if (mi->op != MI_T2_XORI && t2_is_mod_imm(~imm)) return 4u;
            if (mi->op == MI_T2_XORI && imm == 0xFFFFFFFFu) return 4u;
            if (mi->op == MI_T2_ANDI && (imm == 0xFFu || imm == 0xFFFFu ||
                (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u))) return 4u;
            return t2_is_mod_imm(~imm) ? 8u : 12u;
        }
        case MI_T2_BCI: {
            uint32_t imm = (uint32_t)mi->ops[1].u.imm;
            return (t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm))) ? 8u : 16u;
        }
        case MI_T2_TST_BR: {
            if (mi->ops[1].kind != MOP_IMM) return 8u;
            uint32_t imm = (uint32_t)mi->ops[1].u.imm;
            return t2_is_mod_imm(imm) ? 8u : 16u;
        }
        case MI_T2_FBC: case MI_T2_ATOMIC_ST: case MI_T2_PACK_S2:
        case MI_T2_SELECT: case MI_T2_FSELECT:
            return 12u;
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: case MI_T2_CMP_SELECT:
            return 22u;
        case MI_T2_VLD: case MI_T2_VST: {
            int64_t disp = mi->ops[2].u.imm;
            return (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) ? 4u : 24u;
        }
        case MI_T2_LOAD_IMM_FP: case MI_T2_FCMP_SET:
            return 24u;
        case MI_T2_BITOP:
            return (mi->aux_id == 4u) ? 96u : (mi->aux_id >= 5u ? 4u : 8u);
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
            return 96u;
        case MI_T2_SWITCH_TBL:
            return 28u + (uint64_t)mf->jtables.data[mi->ops[1].u.jtable_id].num_entries * 8u;
        default:
            return 16u;
    }
}

static void t2_emit_cond_mov_op(FILE *out, const char *cond_str, MPReg dr, const MOperand *src) {
    if (src->kind == MOP_IMM) {
        uint32_t imm = (uint32_t)src->u.imm;
        const char *suf = (t2_is_lo(dr) && imm <= 255u) ? "" : ".w";
        fprintf(out, "\tmov%s%s %s, #%u\n", cond_str, suf, gp_name(dr), (unsigned)imm);
    } else {
        fprintf(out, "\tmov%s %s, %s\n", cond_str, gp_name(dr), gp_name(src->u.preg));
    }
}

static void t2_emit_cmp_select_body(FILE *out, const MInst *ins) {
    MPReg dr = ins->ops[0].u.preg;
    const MOperand *top = &ins->ops[3];
    const MOperand *fop = &ins->ops[4];
    MCond cc = (MCond)ins->aux_id;
    MCond inv = pir_asm_invert_cond(cc);
    if (top->kind == MOP_PREG && top->u.preg == dr) {
        fprintf(out, "\tit %s\n", pir_asm_arm32_cond_str(inv));
        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(inv), dr, fop);
    } else if (fop->kind == MOP_PREG && fop->u.preg == dr) {
        fprintf(out, "\tit %s\n", pir_asm_arm32_cond_str(cc));
        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(cc), dr, top);
    } else {
        fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(cc), dr, top);
        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(inv), dr, fop);
    }
}

static void t2_emit_cond_cmp(FILE *out, const MInst *ins, MCond *out_cc) {
    switch ((unsigned)ins->op) {
        case MI_T2_BC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->aux_id == 1u && ins->op_count == 6u) {
                if (ins->ops[5].kind == MOP_IMM) {
                    fprintf(out, "\tcmp %s, #%u\n", gp_name(ins->ops[4].u.preg),
                            (unsigned)(uint32_t)ins->ops[5].u.imm);
                } else {
                    fprintf(out, "\tcmp %s, %s\n",
                            gp_name(ins->ops[4].u.preg), gp_name(ins->ops[5].u.preg));
                }
                fprintf(out, "\tit eq\n");
                if (ins->ops[1].kind == MOP_IMM) {
                    fprintf(out, "\tcmpeq %s, #%u\n", gp_name(ins->ops[0].u.preg),
                            (unsigned)(uint32_t)ins->ops[1].u.imm);
                } else {
                    fprintf(out, "\tcmpeq %s, %s\n",
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                }
            } else if (ins->aux_id == 2u && ins->op_count == 6u) {
                if (ins->ops[1].kind == MOP_IMM) {
                    fprintf(out, "\tcmp %s, #%u\n", gp_name(ins->ops[0].u.preg),
                            (unsigned)(uint32_t)ins->ops[1].u.imm);
                } else {
                    fprintf(out, "\tcmp %s, %s\n",
                            gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    fprintf(out, "\tsbcs r12, %s, #%u\n", gp_name(ins->ops[4].u.preg),
                            (unsigned)(uint32_t)ins->ops[5].u.imm);
                } else {
                    fprintf(out, "\tsbcs.w r12, %s, %s\n",
                            gp_name(ins->ops[4].u.preg), gp_name(ins->ops[5].u.preg));
                }
            } else {
                fprintf(out, "\tcmp %s, %s\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;
        case MI_T2_BCI:
            *out_cc = ins->ops[2].u.cond;
            emit_cmp_imm32(out, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;
        case MI_T2_TST_BR: {
            MPReg lhs = ins->ops[0].u.preg;
            *out_cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\ttst.w %s, #%u\n", gp_name(lhs), (unsigned)imm);
                } else {
                    MPReg tmp = pick_tmp(lhs, lhs);
                    emit_li32(out, tmp, imm);
                    fprintf(out, "\ttst.w %s, %s\n", gp_name(lhs), gp_name(tmp));
                }
            } else {
                MPReg rhs = ins->ops[1].u.preg;
                fprintf(out, "\t%s %s, %s\n", (t2_is_lo(lhs) && t2_is_lo(rhs)) ? "tst" : "tst.w",
                        gp_name(lhs), gp_name(rhs));
            }
            return;
        }
        case MI_T2_FBC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                fprintf(out, "\tvcmp.f64 d%u, d%u\n",
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcmp.f32 s%u, s%u\n",
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg));
            }
            fprintf(out, "\tvmrs APSR_nzcv, FPSCR\n");
            return;
        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            *out_cc = (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ;
            fprintf(out, "\tcmp %s, #0\n", gp_name(ins->ops[0].u.preg));
            return;
        default:
            *out_cc = MCOND_EQ;
            return;
    }
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    T2AsmCtx *ctx = (T2AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_T2_LI:
            emit_li32_cached(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_T2_SYM_ADDR: {
            MPReg rd = ins->ops[0].u.preg;
            const char *d = gp_name(rd);
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            if (ins->ops[1].u.sym.is_tls && pir_target_has_native_tls(target)) {
                MPReg tp = pick_tmp(rd, T2_SP);
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tmrc p15, 0, %s, c13, c0, 3\n", gp_name(tp));
                fprintf(out, "\tldr %s, %stls_%u\n", d, lp, seq);
                fprintf(out, "\tb %stls_end_%u\n", lp, seq);
                fprintf(out, "\t.p2align 2\n");
                fprintf(out, "%stls_%u:\n", lp, seq);
                fputs("\t.word ", out);
                pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
                fputs("(TPOFF)\n", out);
                fprintf(out, "%stls_end_%u:\n", lp, seq);
                fprintf(out, "\tadd %s, %s, %s\n", d, gp_name(tp), d);
                if (off != 0) emit_add_imm32(out, rd, rd, off);
                return;
            }
            /* ELF32 SHT_REL R_ARM_THM_MOVW_ABS_NC / R_ARM_THM_MOVT_ABS take a signed 16-bit
             * implicit addend in imm16. Split offsets outside [-32768, 32767]. */
            int64_t inline_off = (off >= -32768 && off <= 32767) ? off : 0;
            int64_t rem_off    = (off >= -32768 && off <= 32767) ? 0 : off;
            fprintf(out, "\tmovw %s, :lower16:", d);
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (inline_off > 0) fprintf(out, "+%" PRId64, inline_off);
            else if (inline_off < 0) fprintf(out, "%" PRId64, inline_off);
            fputc('\n', out);
            fprintf(out, "\tmovt %s, :upper16:", d);
            pir_asm_emit_sym(out, target, sname, NULL, pir_asm_arm32_needs_sym_quote);
            if (inline_off > 0) fprintf(out, "+%" PRId64, inline_off);
            else if (inline_off < 0) fprintf(out, "%" PRId64, inline_off);
            fputc('\n', out);
            if (rem_off != 0) emit_add_imm32(out, rd, rd, rem_off);
            return;
        }

        case MI_T2_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
                           : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh")
                                                : "ldr";
            if (disp >= -255 && disp <= 4095) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(dst), gp_name(base), disp);
            } else if (dst != base) {
                /* Compute effective address directly into dst: zero scratch clobbers during spill reloads! */
                emit_add_imm32(out, dst, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(dst));
            } else {
                MPReg tmp = pick_tmp(dst, base);
                emit_add_imm32(out, tmp, base, disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(dst), gp_name(tmp));
            }
            return;
        }

        case MI_T2_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = (ins->width == 1u) ? "strb"
                           : (ins->width == 2u) ? "strh" : "str";
            if (disp >= -255 && disp <= 4095) {
                if (disp == 0) fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(base));
                else           fprintf(out, "\t%s %s, [%s, #%" PRId64 "]\n", mn, gp_name(src), gp_name(base), disp);
            } else {
                /* Push/pop a low temp reg distinct from src/base so neither r10/r11/r12 is clobbered. */
                MPReg tmp = (src != T2_R0 && base != T2_R0) ? T2_R0
                          : (src != T2_R1 && base != T2_R1) ? T2_R1 : T2_R2;
                fprintf(out, "\tpush {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(src), gp_name(tmp));
                fprintf(out, "\tpop {%s}\n", gp_name(tmp));
            }
            return;
        }

        case MI_T2_LD_IDX: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
                           : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh")
                                                : "ldr";
            if (sh == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(dst), gp_name(base), gp_name(idx));
            } else {
                fprintf(out, "\t%s.w %s, [%s, %s, lsl #%u]\n", mn, gp_name(dst), gp_name(base), gp_name(idx), sh);
            }
            return;
        }

        case MI_T2_ST_IDX: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = (ins->width == 1u) ? "strb"
                           : (ins->width == 2u) ? "strh" : "str";
            if (sh == 0u) {
                fprintf(out, "\t%s %s, [%s, %s]\n", mn, gp_name(src), gp_name(base), gp_name(idx));
            } else {
                fprintf(out, "\t%s.w %s, [%s, %s, lsl #%u]\n", mn, gp_name(src), gp_name(base), gp_name(idx), sh);
            }
            return;
        }

        case MI_T2_PUSH: {
            uint32_t mask = (uint32_t)ins->ops[0].u.imm;
            fputs(((mask & ~0x40FFu) == 0u) ? "\tpush " : "\tpush.w ", out);
            pir_asm_arm32_emit_reg_list(out, mask);
            fputc('\n', out);
            return;
        }

        case MI_T2_POP: {
            uint32_t mask = (uint32_t)ins->ops[0].u.imm;
            fputs(((mask & ~0x80FFu) == 0u) ? "\tpop " : "\tpop.w ", out);
            pir_asm_arm32_emit_reg_list(out, mask);
            fputc('\n', out);
            return;
        }

        case MI_T2_VPUSH:
        case MI_T2_VPOP: {
            uint32_t first = (uint32_t)ins->ops[0].u.imm;
            uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
            const char *mn = (ins->op == MI_T2_VPUSH) ? "vpush" : "vpop";
            if (cnt == 1u) fprintf(out, "\t%s {d%u}\n", mn, first);
            else           fprintf(out, "\t%s {d%u-d%u}\n", mn, first, first + cnt - 1u);
            return;
        }

        case MI_T2_ADJ_SP:
            emit_add_imm32(out, T2_SP, T2_SP, ins->ops[0].u.imm);
            return;

        case MI_T2_ADD: {
            if (ins->aux_id == 8u && ins->op_count == 4u) {
                MPReg dov = ins->ops[1].u.preg;
                const char *dn = gp_name(dov);
                const char *suf = t2_is_lo(dov) ? "" : ".w";
                MCond cc = t2_ovf_alu_cond(ins);
                MCond inv = pir_asm_invert_cond(cc);
                t2_emit_ovf_alu(out, ins);
                fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
                fprintf(out, "\tmov%s%s %s, #1\n", pir_asm_arm32_cond_str(cc), suf, dn);
                fprintf(out, "\tmov%s%s %s, #0\n", pir_asm_arm32_cond_str(inv), suf, dn);
                return;
            }
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg alo = ins->ops[2].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                if (ins->ops[3].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[3].u.imm;
                    if (t2_is_lo(dlo) && t2_is_lo(alo) && imm <= 7u) {
                        fprintf(out, "\tadds %s, %s, #%u\n", gp_name(dlo), gp_name(alo), (unsigned)imm);
                    } else if (t2_is_lo(dlo) && dlo == alo && imm <= 255u) {
                        fprintf(out, "\tadds %s, #%u\n", gp_name(dlo), (unsigned)imm);
                    } else {
                        fprintf(out, "\tadds.w %s, %s, #%u\n", gp_name(dlo), gp_name(alo), (unsigned)imm);
                    }
                } else {
                    MPReg blo = ins->ops[3].u.preg;
                    if (t2_is_lo(dlo) && t2_is_lo(alo) && t2_is_lo(blo)) {
                        fprintf(out, "\tadds %s, %s, %s\n", gp_name(dlo), gp_name(alo), gp_name(blo));
                    } else {
                        fprintf(out, "\tadds.w %s, %s, %s\n", gp_name(dlo), gp_name(alo), gp_name(blo));
                    }
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    fprintf(out, "\tadc %s, %s, #%u\n", gp_name(dhi), gp_name(ahi),
                            (unsigned)(uint32_t)ins->ops[5].u.imm);
                } else {
                    fprintf(out, "\tadc.w %s, %s, %s\n",
                            gp_name(dhi), gp_name(ahi), gp_name(ins->ops[5].u.preg));
                }
                return;
            }
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *sh = t2_shift_name(ins->aux_id);
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\tadd.w %s, %s, %s, %s #%u\n",
                        gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
                fprintf(out, "\tadds %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            } else if (d == a && d != T2_SP && b != T2_SP) {
                fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(b));
            } else if (d == b && d != T2_SP && a != T2_SP) {
                fprintf(out, "\tadd %s, %s\n", gp_name(d), gp_name(a));
            } else {
                fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_ADDI:
            if (ins->aux_id == 1u) {
                fprintf(out, "\trsb.w %s, %s, #%u\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                        (unsigned)(uint32_t)ins->ops[2].u.imm);
                return;
            }
            emit_add_imm32(out, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return;

        case MI_T2_SUB: {
            if (ins->aux_id == 8u && ins->op_count == 4u) {
                MPReg dov = ins->ops[1].u.preg;
                const char *dn = gp_name(dov);
                const char *suf = t2_is_lo(dov) ? "" : ".w";
                MCond cc = t2_ovf_alu_cond(ins);
                MCond inv = pir_asm_invert_cond(cc);
                t2_emit_ovf_alu(out, ins);
                fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
                fprintf(out, "\tmov%s%s %s, #1\n", pir_asm_arm32_cond_str(cc), suf, dn);
                fprintf(out, "\tmov%s%s %s, #0\n", pir_asm_arm32_cond_str(inv), suf, dn);
                return;
            }
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg alo = ins->ops[2].u.preg;
                MPReg ahi = ins->ops[4].u.preg;
                if (ins->ops[3].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[3].u.imm;
                    if (t2_is_lo(dlo) && t2_is_lo(alo) && imm <= 7u) {
                        fprintf(out, "\tsubs %s, %s, #%u\n", gp_name(dlo), gp_name(alo), (unsigned)imm);
                    } else if (t2_is_lo(dlo) && dlo == alo && imm <= 255u) {
                        fprintf(out, "\tsubs %s, #%u\n", gp_name(dlo), (unsigned)imm);
                    } else {
                        fprintf(out, "\tsubs.w %s, %s, #%u\n", gp_name(dlo), gp_name(alo), (unsigned)imm);
                    }
                } else {
                    MPReg blo = ins->ops[3].u.preg;
                    if (t2_is_lo(dlo) && t2_is_lo(alo) && t2_is_lo(blo)) {
                        fprintf(out, "\tsubs %s, %s, %s\n", gp_name(dlo), gp_name(alo), gp_name(blo));
                    } else {
                        fprintf(out, "\tsubs.w %s, %s, %s\n", gp_name(dlo), gp_name(alo), gp_name(blo));
                    }
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    fprintf(out, "\tsbc %s, %s, #%u\n", gp_name(dhi), gp_name(ahi),
                            (unsigned)(uint32_t)ins->ops[5].u.imm);
                } else {
                    fprintf(out, "\tsbc.w %s, %s, %s\n",
                            gp_name(dhi), gp_name(ahi), gp_name(ins->ops[5].u.preg));
                }
                return;
            }
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->aux_id == 7u && ins->aux_width > 0u) {
                fprintf(out, "\trsb.w %s, %s, %s, lsl #%u\n",
                        gp_name(d), gp_name(a), gp_name(b), (unsigned)ins->aux_width);
                return;
            }
            const char *sh = t2_shift_name(ins->aux_id);
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\tsub.w %s, %s, %s, %s #%u\n",
                        gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
                fprintf(out, "\tsubs %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            } else {
                fprintf(out, "\tsub.w %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_NEG: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (t2_is_lo(d) && t2_is_lo(s)) {
                fprintf(out, "\trsbs %s, %s, #0\n", gp_name(d), gp_name(s));
            } else {
                fprintf(out, "\trsb.w %s, %s, #0\n", gp_name(d), gp_name(s));
            }
            return;
        }

        case MI_T2_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->aux_id == 1u) {
                fprintf(out, "\tsmmul %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
                return;
            }
            if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b) && (d == a || d == b)) {
                MPReg other = (d == a) ? b : a;
                fprintf(out, "\tmuls %s, %s, %s\n", gp_name(d), gp_name(other), gp_name(d));
            } else {
                fprintf(out, "\tmul %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_MLA:
            fprintf(out, "\t%s %s, %s, %s, %s\n",
                    (ins->aux_id == 1u) ? "smlabb" : "mla",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;

        case MI_T2_MLS:
            fprintf(out, "\tmls %s, %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;

        case MI_T2_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
            if (dlo == dhi) {
                /* ARMv7-M smull/umull only requires RdLo != RdHi (may equal Rn/Rm). */
                MPReg tmp = (dhi == T2_R12) ? T2_R11 : T2_R12;
                fprintf(out, "\t%s %s, %s, %s, %s\n",
                        ins->is_signed ? "smull" : "umull",
                        gp_name(tmp), gp_name(dhi), gp_name(lhs), gp_name(rhs));
            } else {
                fprintf(out, "\t%s %s, %s, %s, %s\n",
                        ins->is_signed ? "smull" : "umull",
                        gp_name(dlo), gp_name(dhi), gp_name(lhs), gp_name(rhs));
            }
            return;
        }

        case MI_T2_DIV:
            fprintf(out, "\t%s %s, %s, %s\n",
                    ins->is_signed ? "sdiv" : "udiv",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *sh = t2_shift_name(ins->aux_id);
            if (ins->op == MI_T2_AND && ins->aux_lane2 == 1u) {
                if (sh != NULL && ins->aux_width > 0u) {
                    fprintf(out, "\tbic.w %s, %s, %s, %s #%u\n",
                            gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
                } else if (d == a && t2_is_lo(d) && t2_is_lo(b)) {
                    fprintf(out, "\tbics %s, %s\n", gp_name(d), gp_name(b));
                } else {
                    fprintf(out, "\tbic.w %s, %s, %s\n", gp_name(d), gp_name(a), gp_name(b));
                }
                return;
            }
            if (sh != NULL && ins->aux_width > 0u) {
                const char *mn = (ins->op == MI_T2_AND) ? "and.w"
                               : (ins->op == MI_T2_OR)  ? "orr.w" : "eor.w";
                fprintf(out, "\t%s %s, %s, %s, %s #%u\n",
                        mn, gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b) && (d == a || d == b)) {
                MPReg other = (d == a) ? b : a;
                const char *mn = (ins->op == MI_T2_AND) ? "ands"
                               : (ins->op == MI_T2_OR)  ? "orrs" : "eors";
                fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(other));
            } else {
                const char *mn = (ins->op == MI_T2_AND) ? "and.w"
                               : (ins->op == MI_T2_OR)  ? "orr.w" : "eor.w";
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->op == MI_T2_ANDI) {
                if (imm == 0xFFu) {
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(d) && t2_is_lo(s)) ? "uxtb" : "uxtb.w",
                            gp_name(d), gp_name(s));
                    return;
                }
                if (imm == 0xFFFFu) {
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(d) && t2_is_lo(s)) ? "uxth" : "uxth.w",
                            gp_name(d), gp_name(s));
                    return;
                }
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\tand.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
                if (t2_is_mod_imm(~imm)) {
                    fprintf(out, "\tbic.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)(~imm));
                    return;
                }
                if (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u;
                    uint32_t t = imm;
                    while (t != 0u) { w++; t >>= 1u; }
                    fprintf(out, "\tubfx %s, %s, #0, #%u\n", gp_name(d), gp_name(s), w);
                    return;
                }
            } else if (ins->op == MI_T2_ORI) {
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\torr.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
                if (t2_is_mod_imm(~imm)) {
                    fprintf(out, "\torn.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)(~imm));
                    return;
                }
            } else { /* MI_T2_XORI */
                if (imm == 0xFFFFFFFFu) {
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(d) && t2_is_lo(s)) ? "mvns" : "mvn.w",
                            gp_name(d), gp_name(s));
                    return;
                }
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\teor.w %s, %s, #%u\n", gp_name(d), gp_name(s), (unsigned)imm);
                    return;
                }
            }
            const char *mn = (ins->op == MI_T2_ANDI) ? "and.w"
                           : (ins->op == MI_T2_ORI)  ? "orr.w" : "eor.w";
            if (ctx->r12_valid && ctx->r12_val == imm && s != T2_R12 && d != T2_R12) {
                fprintf(out, "\t%s %s, %s, r12\n", mn, gp_name(d), gp_name(s));
            } else if (d != s) {
                emit_li32_cached(ctx, d, imm);
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(s), gp_name(d));
                if (d == T2_R12) ctx->r12_valid = false;
            } else {
                MPReg tmp = pick_tmp(d, s);
                emit_li32_cached(ctx, tmp, imm);
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(s), gp_name(tmp));
                if (d == T2_R12) ctx->r12_valid = false;
            }
            return;
        }

        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            bool is_ror = (ins->op == MI_T2_LSR && ins->aux_id == 1u);
            if (d == a && t2_is_lo(d) && t2_is_lo(b)) {
                const char *mn = is_ror ? "rors"
                               : (ins->op == MI_T2_SHL) ? "lsls"
                               : (ins->op == MI_T2_LSR) ? "lsrs" : "asrs";
                fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(b));
            } else {
                const char *mn = is_ror ? "ror.w"
                               : (ins->op == MI_T2_SHL) ? "lsl.w"
                               : (ins->op == MI_T2_LSR) ? "lsr.w" : "asr.w";
                fprintf(out, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            bool is_ror = (ins->op == MI_T2_LSRI && ins->aux_id == 1u);
            if (sh == 0u) {
                if (d != s) fprintf(out, "\tmov %s, %s\n", gp_name(d), gp_name(s));
            } else if (is_ror) {
                fprintf(out, "\tror.w %s, %s, #%u\n", gp_name(d), gp_name(s), sh);
            } else if (t2_is_lo(d) && t2_is_lo(s)) {
                const char *mn = (ins->op == MI_T2_SHLI) ? "lsls"
                               : (ins->op == MI_T2_LSRI) ? "lsrs" : "asrs";
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), sh);
            } else {
                const char *mn = (ins->op == MI_T2_SHLI) ? "lsl.w"
                               : (ins->op == MI_T2_LSRI) ? "lsr.w" : "asr.w";
                fprintf(out, "\t%s %s, %s, #%u\n", mn, gp_name(d), gp_name(s), sh);
            }
            return;
        }

        case MI_T2_EXT: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            bool nar = t2_is_lo(d) && t2_is_lo(s);
            const char *mn = (ins->width == 1u)
                             ? (ins->is_signed ? (nar ? "sxtb" : "sxtb.w") : (nar ? "uxtb" : "uxtb.w"))
                             : (ins->is_signed ? (nar ? "sxth" : "sxth.w") : (nar ? "uxth" : "uxth.w"));
            fprintf(out, "\t%s %s, %s\n", mn, gp_name(d), gp_name(s));
            return;
        }

        case MI_T2_BITOP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 0u) {
                fprintf(out, "\tclz %s, %s\n", gp_name(d), gp_name(s));
            } else if (ins->aux_id == 1u) {
                fprintf(out, "\trbit %s, %s\n", gp_name(d), gp_name(s));
                fprintf(out, "\tclz %s, %s\n", gp_name(d), gp_name(d));
            } else if (ins->aux_id == 2u) {
                if (ins->width == 2u) {
                    fprintf(out, "\trev16 %s, %s\n", gp_name(d), gp_name(s));
                    fprintf(out, "\tuxth %s, %s\n", gp_name(d), gp_name(d));
                } else {
                    fprintf(out, "\trev %s, %s\n", gp_name(d), gp_name(s));
                }
            } else if (ins->aux_id == 3u) {
                fprintf(out, "\trbit %s, %s\n", gp_name(d), gp_name(s));
            } else if (ins->aux_id == 5u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t lsb = imm & 0xFFu;
                uint32_t w   = (imm >> 8u) & 0xFFu;
                fprintf(out, "\tubfx %s, %s, #%u, #%u\n", gp_name(d), gp_name(s), lsb, w);
            } else if (ins->aux_id == 6u) {
                uint32_t sat = (uint32_t)ins->ops[2].u.imm;
                fprintf(out, "\tusat %s, #%u, %s\n", gp_name(d), sat, gp_name(s));
            } else if (ins->aux_id == 7u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t sat = imm & 0xFFu;
                uint32_t sh  = (imm >> 8u) & 0x1Fu;
                if (sh != 0u) {
                    fprintf(out, "\tssat %s, #%u, %s, asr #%u\n", gp_name(d), sat, gp_name(s), sh);
                } else {
                    fprintf(out, "\tssat %s, #%u, %s\n", gp_name(d), sat, gp_name(s));
                }
            } else {
                /* SWAR 32-bit popcount using two temps distinct from d and s. */
                static const MPReg CANDS[4] = { T2_R12, T2_R11, T2_R10, T2_R0 };
                MPReg t0 = MREG_NONE, t1 = MREG_NONE;
                for (uint32_t k = 0u; k < 4u; ++k) {
                    if (CANDS[k] != d && CANDS[k] != s) {
                        if (t0 == MREG_NONE) t0 = CANDS[k];
                        else { t1 = CANDS[k]; break; }
                    }
                }
                uint32_t save_mask = 0u;
                if (t0 != T2_R12) save_mask |= (1u << t2_reg_num(t0));
                if (t1 != T2_R12) save_mask |= (1u << t2_reg_num(t1));
                if (save_mask != 0u) {
                    fputs("\tpush.w ", out); pir_asm_arm32_emit_reg_list(out, save_mask); fputc('\n', out);
                }
                const char *dn = gp_name(d), *sn = gp_name(s), *a = gp_name(t0), *b = gp_name(t1);
                if (d != s) fprintf(out, "\tmov %s, %s\n", dn, sn);
                emit_li32(out, t0, 0x55555555u);
                fprintf(out, "\tand.w %s, %s, %s, lsr #1\n", b, a, dn);
                fprintf(out, "\tsub.w %s, %s, %s\n", dn, dn, b);
                emit_li32(out, t0, 0x33333333u);
                fprintf(out, "\tand.w %s, %s, %s\n", b, dn, a);
                fprintf(out, "\tand.w %s, %s, %s, lsr #2\n", dn, a, dn);
                fprintf(out, "\tadd.w %s, %s, %s\n", dn, dn, b);
                emit_li32(out, t0, 0x0F0F0F0Fu);
                fprintf(out, "\tadd.w %s, %s, %s, lsr #4\n", dn, dn, dn);
                fprintf(out, "\tand.w %s, %s, %s\n", dn, dn, a);
                emit_li32(out, t0, 0x01010101u);
                fprintf(out, "\tmul %s, %s, %s\n", dn, dn, a);
                fprintf(out, "\tlsr.w %s, %s, #24\n", dn, dn);
                if (save_mask != 0u) {
                    fputs("\tpop.w ", out); pir_asm_arm32_emit_reg_list(out, save_mask); fputc('\n', out);
                }
            }
            return;
        }

        case MI_T2_CMP_SET: {
            MPReg dr = ins->ops[0].u.preg;
            const char *d = gp_name(dr);
            const char *suf = t2_is_lo(dr) ? "" : ".w";
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
            fprintf(out, "\tmov%s%s %s, #1\n", pir_asm_arm32_cond_str(cc), suf, d);
            fprintf(out, "\tmov%s%s %s, #0\n", pir_asm_arm32_cond_str(inv), suf, d);
            return;
        }

        case MI_T2_CMPI_SET: {
            MPReg dr = ins->ops[0].u.preg;
            const char *d = gp_name(dr);
            const char *suf = t2_is_lo(dr) ? "" : ".w";
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            emit_cmp_imm32(out, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
            fprintf(out, "\tmov%s%s %s, #1\n", pir_asm_arm32_cond_str(cc), suf, d);
            fprintf(out, "\tmov%s%s %s, #0\n", pir_asm_arm32_cond_str(inv), suf, d);
            return;
        }

        case MI_T2_SELECT: {
            MPReg dr = ins->ops[0].u.preg, tr = ins->ops[2].u.preg, fr = ins->ops[3].u.preg;
            const char *d = gp_name(dr);
            const char *c = gp_name(ins->ops[1].u.preg);
            const char *tv = gp_name(tr);
            const char *fv = gp_name(fr);
            if (tr == fr) {
                if (dr != tr) fprintf(out, "\tmov %s, %s\n", d, tv);
                return;
            }
            fprintf(out, "\tcmp %s, #0\n", c);
            if (dr == tr) {
                fprintf(out, "\tit eq\n\tmoveq %s, %s\n", d, fv);
            } else if (dr == fr) {
                fprintf(out, "\tit ne\n\tmovne %s, %s\n", d, tv);
            } else {
                fprintf(out, "\tite ne\n\tmovne %s, %s\n\tmoveq %s, %s\n", d, tv, d, fv);
            }
            return;
        }

        case MI_T2_CMP_SELECT: {
            MPReg dr = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg;
            if (t2_common_op_same(&ins->ops[3], &ins->ops[4])) {
                if (ins->ops[3].kind == MOP_IMM) {
                    emit_li32(out, dr, (uint32_t)ins->ops[3].u.imm);
                } else if (dr != ins->ops[3].u.preg) {
                    fprintf(out, "\tmov %s, %s\n", gp_name(dr), gp_name(ins->ops[3].u.preg));
                }
                return;
            }
            if (ins->aux_id2 == 1u) {
                if (ins->ops[2].kind == MOP_IMM) {
                    emit_tst_imm32(ctx, lhs, (uint32_t)ins->ops[2].u.imm);
                } else {
                    MPReg rhs = ins->ops[2].u.preg;
                    fprintf(out, "\t%s %s, %s\n", (t2_is_lo(lhs) && t2_is_lo(rhs)) ? "tst" : "tst.w",
                            gp_name(lhs), gp_name(rhs));
                }
            } else if (ins->ops[2].kind == MOP_IMM) {
                emit_cmp_imm32(out, lhs, (uint32_t)ins->ops[2].u.imm);
            } else {
                fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(ins->ops[2].u.preg));
            }
            t2_emit_cmp_select_body(out, ins);
            return;
        }

        case MI_T2_VLD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool is64 = (ins->width == 8u);
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                if (is64) fprintf(out, "\tvldr.64 d%u, [%s, #%" PRId64 "]\n", t2_reg_num(dst), gp_name(base), disp);
                else      fprintf(out, "\tvldr.32 s%u, [%s, #%" PRId64 "]\n", t2_s_reg(dst), gp_name(base), disp);
            } else {
                MPReg tmp = pick_tmp(base, T2_SP);
                fprintf(out, "\tpush.w {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                if (is64) fprintf(out, "\tvldr.64 d%u, [%s]\n", t2_reg_num(dst), gp_name(tmp));
                else      fprintf(out, "\tvldr.32 s%u, [%s]\n", t2_s_reg(dst), gp_name(tmp));
                fprintf(out, "\tpop.w {%s}\n", gp_name(tmp));
            }
            return;
        }

        case MI_T2_VST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool is64 = (ins->width == 8u);
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                if (is64) fprintf(out, "\tvstr.64 d%u, [%s, #%" PRId64 "]\n", t2_reg_num(src), gp_name(base), disp);
                else      fprintf(out, "\tvstr.32 s%u, [%s, #%" PRId64 "]\n", t2_s_reg(src), gp_name(base), disp);
            } else {
                MPReg tmp = pick_tmp(base, T2_SP);
                fprintf(out, "\tpush.w {%s}\n", gp_name(tmp));
                emit_add_imm32(out, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                if (is64) fprintf(out, "\tvstr.64 d%u, [%s]\n", t2_reg_num(src), gp_name(tmp));
                else      fprintf(out, "\tvstr.32 s%u, [%s]\n", t2_s_reg(src), gp_name(tmp));
                fprintf(out, "\tpop.w {%s}\n", gp_name(tmp));
            }
            return;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                if (ins->width == 8u) fprintf(out, "\tvmov.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(s));
                else                  fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_reg(d), t2_s_reg(s));
            }
            return;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            const char *vimm = t2_vfp_imm_str(bits, ins->width == 8u);
            if (vimm) {
                if (ins->width == 8u) fprintf(out, "\tvmov.f64 d%u, #%s\n", t2_reg_num(d), vimm);
                else                  fprintf(out, "\tvmov.f32 s%u, #%s\n", t2_s_reg(d), vimm);
                return;
            }
            if (ins->width == 8u) {
                emit_li32_cached(ctx, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                emit_li32(out, T2_R11, (uint32_t)((bits >> 32u) & 0xFFFFFFFFu));
                fprintf(out, "\tvmov d%u, r12, r11\n", t2_reg_num(d));
            } else {
                emit_li32_cached(ctx, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                fprintf(out, "\tvmov s%u, r12\n", t2_s_reg(d));
            }
            return;
        }

        case MI_T2_VMOV_G2S:
            fprintf(out, "\tvmov s%u, %s\n", t2_s_reg(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_T2_VMOV_S2G:
            fprintf(out, "\tvmov %s, s%u\n", gp_name(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg));
            return;

        case MI_T2_VMOV_G2D:
            fprintf(out, "\tvmov d%u, %s, %s\n",
                    t2_reg_num(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_T2_VMOV_D2G:
            fprintf(out, "\tvmov %s, %s, d%u\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), t2_reg_num(ins->ops[2].u.preg));
            return;

        case MI_T2_PACK_S2: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == b && d != a) {
                fprintf(out, "\tvmov.f32 s30, s%u\n", t2_s_lo(b));
                fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(a));
                fprintf(out, "\tvmov.f32 s%u, s30\n", t2_s_hi(d));
            } else {
                if (d != a) fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_lo(d), t2_s_lo(a));
                fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_hi(d), t2_s_lo(b));
            }
            return;
        }

        case MI_T2_UNPACK_S: {
            uint32_t d_s = t2_s_lo(ins->ops[0].u.preg);
            uint32_t s_s = t2_s_lo(ins->ops[1].u.preg) + (uint32_t)(ins->aux_width & 1u);
            if (d_s != s_s) fprintf(out, "\tvmov.f32 s%u, s%u\n", d_s, s_s);
            return;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV: {
            const char *mn = (ins->op == MI_T2_FADD) ? "vadd"
                           : (ins->op == MI_T2_FSUB) ? "vsub"
                           : (ins->op == MI_T2_FMUL) ? "vmul" : "vdiv";
            if (ins->width == 8u) {
                fprintf(out, "\t%s.f64 d%u, d%u, d%u\n", mn,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg), t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\t%s.f32 s%u, s%u, s%u\n", mn,
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg), t2_s_reg(ins->ops[2].u.preg));
            }
            return;
        }

        case MI_T2_FMADD: {
            static const char *const FMA_MN[4] = { "vfma", "vfms", "vfnma", "vfnms" };
            const char *mn = FMA_MN[ins->aux_id & 3u];
            if (ins->width == 8u) {
                fprintf(out, "\t%s.f64 d%u, d%u, d%u\n", mn,
                        t2_reg_num(ins->ops[0].u.preg),
                        t2_reg_num(ins->ops[1].u.preg),
                        t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\t%s.f32 s%u, s%u, s%u\n", mn,
                        t2_s_reg(ins->ops[0].u.preg),
                        t2_s_reg(ins->ops[1].u.preg),
                        t2_s_reg(ins->ops[2].u.preg));
            }
            return;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT: {
            const char *mn = (ins->op == MI_T2_FNEG) ? "vneg"
                           : (ins->op == MI_T2_FABS) ? "vabs" : "vsqrt";
            if (ins->width == 8u) {
                fprintf(out, "\t%s.f64 d%u, d%u\n", mn,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\t%s.f32 s%u, s%u\n", mn,
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg));
            }
            return;
        }

        case MI_T2_FCVT_F2F:
            if (ins->width == 8u) {
                fprintf(out, "\tvcvt.f64.f32 d%u, s%u\n",
                        t2_reg_num(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcvt.f32.f64 s%u, d%u\n",
                        t2_s_reg(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            }
            return;

        case MI_T2_FCVT_I2F: {
            const char *st = ins->is_signed ? "s32" : "u32";
            fprintf(out, "\tvmov s30, %s\n", gp_name(ins->ops[1].u.preg));
            if (ins->width == 8u) {
                fprintf(out, "\tvcvt.f64.%s d%u, s30\n", st, t2_reg_num(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tvcvt.f32.%s s%u, s30\n", st, t2_s_reg(ins->ops[0].u.preg));
            }
            return;
        }

        case MI_T2_FCVT_F2I: {
            const char *dt = ins->is_signed ? "s32" : "u32";
            if (ins->width == 8u) {
                fprintf(out, "\tvcvt.%s.f64 s30, d%u\n", dt, t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcvt.%s.f32 s30, s%u\n", dt, t2_s_reg(ins->ops[1].u.preg));
            }
            fprintf(out, "\tvmov %s, s30\n", gp_name(ins->ops[0].u.preg));
            return;
        }

        case MI_T2_FCMP_SET: {
            const char *d = gp_name(ins->ops[0].u.preg);
            if (ins->width == 8u) {
                fprintf(out, "\tvcmp.f64 d%u, d%u\n",
                        t2_reg_num(ins->ops[1].u.preg), t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\tvcmp.f32 s%u, s%u\n",
                        t2_s_reg(ins->ops[1].u.preg), t2_s_reg(ins->ops[2].u.preg));
            }
            fprintf(out, "\tvmrs APSR_nzcv, FPSCR\n");
            if (ins->aux_id == 2u) {
                /* ONE: !VS && NE */
                fprintf(out, "\tmov.w %s, #0\n", d);
                fprintf(out, "\tit vc\n\tmovvc.w %s, #1\n", d);
                fprintf(out, "\tit eq\n\tmoveq.w %s, #0\n", d);
            } else if (ins->aux_id == 1u) {
                /* UEQ (or unord_true): VS || cc */
                MCond cc = ins->ops[3].u.cond;
                fprintf(out, "\tmov.w %s, #0\n", d);
                fprintf(out, "\tit vs\n\tmovvs.w %s, #1\n", d);
                fprintf(out, "\tit %s\n\tmov%s.w %s, #1\n", pir_asm_arm32_cond_str(cc), pir_asm_arm32_cond_str(cc), d);
            } else {
                MCond cc = ins->ops[3].u.cond;
                MCond inv = pir_asm_invert_cond(cc);
                fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(cc));
                fprintf(out, "\tmov%s.w %s, #1\n", pir_asm_arm32_cond_str(cc), d);
                fprintf(out, "\tmov%s.w %s, #0\n", pir_asm_arm32_cond_str(inv), d);
            }
            return;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (tv == fv) {
                if (d != tv) {
                    if (ins->width == 8u) fprintf(out, "\tvmov.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                    else                  fprintf(out, "\tvmov.f32 s%u, s%u\n", t2_s_reg(d), t2_s_reg(tv));
                }
                return;
            }
            fprintf(out, "\tcmp %s, #0\n", gp_name(c));
            if (d == tv) {
                fprintf(out, "\tit eq\n");
                if (ins->width == 8u) fprintf(out, "\tvmoveq.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(fv));
                else                  fprintf(out, "\tvmoveq.f32 s%u, s%u\n", t2_s_reg(d), t2_s_reg(fv));
            } else if (d == fv) {
                fprintf(out, "\tit ne\n");
                if (ins->width == 8u) fprintf(out, "\tvmovne.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                else                  fprintf(out, "\tvmovne.f32 s%u, s%u\n", t2_s_reg(d), t2_s_reg(tv));
            } else {
                fprintf(out, "\tite ne\n");
                if (ins->width == 8u) {
                    fprintf(out, "\tvmovne.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(tv));
                    fprintf(out, "\tvmoveq.f64 d%u, d%u\n", t2_reg_num(d), t2_reg_num(fv));
                } else {
                    fprintf(out, "\tvmovne.f32 s%u, s%u\n", t2_s_reg(d), t2_s_reg(tv));
                    fprintf(out, "\tvmoveq.f32 s%u, s%u\n", t2_s_reg(d), t2_s_reg(fv));
                }
            }
            return;
        }

        case MI_T2_DMB:
            fprintf(out, "\tdmb ish\n");
            return;

        case MI_T2_ATOMIC_LD: {
            if (pir_arm_has_lda_stl(target)) {
                const char *mn = (ins->width == 1u) ? "ldab" : (ins->width == 2u) ? "ldah" : "lda";
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                return;
            }
            const char *mn = (ins->width == 1u) ? "ldrb.w" : (ins->width == 2u) ? "ldrh.w" : "ldr.w";
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_ST: {
            if (pir_arm_has_lda_stl(target)) {
                const char *mn = (ins->width == 1u) ? "stlb" : (ins->width == 2u) ? "stlh" : "stl";
                fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
                return;
            }
            const char *mn = (ins->width == 1u) ? "strb.w" : (ins->width == 2u) ? "strh.w" : "str.w";
            fprintf(out, "\tdmb ish\n");
            fprintf(out, "\t%s %s, [%s]\n", mn, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            MPReg t_nv = T2_R12, t_st = T2_R11;
            const char *ldx = (ins->width == 1u) ? "ldrexb" : (ins->width == 2u) ? "ldrexh" : "ldrex";
            const char *stx = (ins->width == 1u) ? "strexb" : (ins->width == 2u) ? "strexh" : "strex";
            uint32_t seq = ctx->local_lbl_seq++;
            fprintf(out, "\tdmb ish\n");
            fprintf(out, "%srmw_%u:\n", lp, seq);
            fprintf(out, "\t%s %s, [%s]\n", ldx, gp_name(d), gp_name(p));
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: fprintf(out, "\tmov %s, %s\n", gp_name(t_nv), gp_name(v)); break;
                case PIR_RMW_ADD:  fprintf(out, "\tadd.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_SUB:  fprintf(out, "\tsub.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_AND:  fprintf(out, "\tand.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_OR:   fprintf(out, "\torr.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_XOR:  fprintf(out, "\teor.w %s, %s, %s\n", gp_name(t_nv), gp_name(d), gp_name(v)); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            fprintf(out, "\t%s %s, %s, [%s]\n", stx, gp_name(t_st), gp_name(t_nv), gp_name(p));
            fprintf(out, "\tcmp %s, #0\n", gp_name(t_st));
            fprintf(out, "\tbne %srmw_%u\n", lp, seq);
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            const char *ldx = (ins->width == 1u) ? "ldrexb" : (ins->width == 2u) ? "ldrexh" : "ldrex";
            const char *stx = (ins->width == 1u) ? "strexb" : (ins->width == 2u) ? "strexh" : "strex";
            uint32_t seq = ctx->local_lbl_seq++;
            fprintf(out, "\tdmb ish\n");
            fprintf(out, "%scas_lp_%u:\n", lp, seq);
            fprintf(out, "\t%s %s, [%s]\n", ldx, gp_name(d_old), gp_name(p));
            fprintf(out, "\tcmp %s, %s\n", gp_name(d_old), gp_name(exp));
            fprintf(out, "\tbne %scas_fail_%u\n", lp, seq);
            fprintf(out, "\t%s r12, %s, [%s]\n", stx, gp_name(des), gp_name(p));
            fprintf(out, "\tcmp r12, #0\n");
            fprintf(out, "\tbne %scas_lp_%u\n", lp, seq);
            fprintf(out, "\tmov.w %s, #1\n", gp_name(d_ok));
            fprintf(out, "\tb %scas_done_%u\n", lp, seq);
            fprintf(out, "%scas_fail_%u:\n", lp, seq);
            fprintf(out, "\tclrex\n");
            fprintf(out, "\tmov.w %s, #0\n", gp_name(d_ok));
            fprintf(out, "%scas_done_%u:\n", lp, seq);
            fprintf(out, "\tdmb ish\n");
            return;
        }

        case MI_T2_B:
            fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            t2_emit_cond_cmp(out, ins, &cc);
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_FBC: {
            MCond cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                fprintf(out, "\tvcmp.f64 d%u, d%u\n",
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvcmp.f32 s%u, s%u\n",
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg));
            }
            fprintf(out, "\tvmrs APSR_nzcv, FPSCR\n");
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc), lp, mf->fn_index,
                    redir_blk(ctx, ins->ops[3].u.block_id));
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MCond cc = MCOND_EQ;
            t2_emit_cond_cmp(out, ins, &cc);
            fprintf(out, "\tb%s %sF%u_B%u\n", pir_asm_arm32_cond_str(cc),
                    lp, mf->fn_index, redir_blk(ctx, ins->ops[1].u.block_id));
            return;
        }

        case MI_T2_CALL:
            fputs("\tbl ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_T2_CALL_IND: {
            MPReg fnr = ins->ops[0].u.preg;
            if (fnr == T2_LR) {
                fprintf(out, "\tmov r12, lr\n\tblx r12\n");
            } else {
                fprintf(out, "\tblx %s\n", gp_name(fnr));
            }
            return;
        }

        case MI_T2_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            MPReg tmp = pick_tmp(idx, idx);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            emit_cmp_imm32(out, idx, jt->num_entries);
            fprintf(out, "\tbhs %sF%u_B%u\n", lp, mf->fn_index, def_b);

            /* Prefer compact tbb (1B/entry) or tbh (2B/entry), emitting tiny forward
             * branch trampolines right after the table for any backward targets! */
            uint32_t max_fwd_tgt = ctx->cur_blk;
            uint32_t *bwd_tgts = NULL;
            uint32_t nbwd = 0u;
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint32_t tb = redir_blk(ctx, jt->targets[k]);
                if (tb > ctx->cur_blk) {
                    if (tb > max_fwd_tgt) max_fwd_tgt = tb;
                } else {
                    bool seen = false;
                    for (uint32_t q = 0u; q < nbwd; ++q) {
                        if (bwd_tgts[q] == tb) { seen = true; break; }
                    }
                    if (!seen) {
                        if (!bwd_tgts) {
                            bwd_tgts = (uint32_t *)malloc((size_t)jt->num_entries * sizeof(uint32_t));
                            if (!bwd_tgts) abort();
                        }
                        bwd_tgts[nbwd++] = tb;
                    }
                }
            }

            uint64_t max_bytes = 0u;
            for (uint32_t bi = ctx->cur_blk + 1u; bi < max_fwd_tgt && bi < mf->blocks.len; ++bi) {
                if (ctx->blk_skip && ctx->blk_skip[bi]) continue;
                const MBlock *mb = &mf->blocks.data[bi];
                for (uint32_t ii = 0u; ii < mb->insts.len; ++ii) {
                    max_bytes += t2_inst_max_bytes(mf, &mb->insts.data[ii]);
                }
            }
            uint64_t tramp_bytes = (uint64_t)nbwd * 4u;

            if (max_bytes + (uint64_t)jt->num_entries + 2u + tramp_bytes <= 480u) {
                fprintf(out, "\ttbb [pc, %s]\n", gp_name(idx));
                fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint32_t tb = redir_blk(ctx, jt->targets[k]);
                    if (tb > ctx->cur_blk) {
                        fprintf(out, "\t.byte (%sF%u_B%u - %sF%u_JT%u) / 2\n",
                                lp, mf->fn_index, tb, lp, mf->fn_index, jtid);
                    } else {
                        uint32_t ti = 0u;
                        while (ti < nbwd && bwd_tgts[ti] != tb) ti++;
                        fprintf(out, "\t.byte (%sF%u_JT%u_TR%u - %sF%u_JT%u) / 2\n",
                                lp, mf->fn_index, jtid, ti, lp, mf->fn_index, jtid);
                    }
                }
                fprintf(out, "\t.balign 2\n");
                for (uint32_t ti = 0u; ti < nbwd; ++ti) {
                    fprintf(out, "%sF%u_JT%u_TR%u:\n", lp, mf->fn_index, jtid, ti);
                    fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, bwd_tgts[ti]);
                }
                free(bwd_tgts);
                return;
            }
            if (max_bytes + (uint64_t)jt->num_entries * 2u + tramp_bytes <= 120000u) {
                fprintf(out, "\ttbh [pc, %s, lsl #1]\n", gp_name(idx));
                fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint32_t tb = redir_blk(ctx, jt->targets[k]);
                    if (tb > ctx->cur_blk) {
                        fprintf(out, "\t.short (%sF%u_B%u - %sF%u_JT%u) / 2\n",
                                lp, mf->fn_index, tb, lp, mf->fn_index, jtid);
                    } else {
                        uint32_t ti = 0u;
                        while (ti < nbwd && bwd_tgts[ti] != tb) ti++;
                        fprintf(out, "\t.short (%sF%u_JT%u_TR%u - %sF%u_JT%u) / 2\n",
                                lp, mf->fn_index, jtid, ti, lp, mf->fn_index, jtid);
                    }
                }
                for (uint32_t ti = 0u; ti < nbwd; ++ti) {
                    fprintf(out, "%sF%u_JT%u_TR%u:\n", lp, mf->fn_index, jtid, ti);
                    fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, bwd_tgts[ti]);
                }
                free(bwd_tgts);
                return;
            }
            free(bwd_tgts);

            fprintf(out, "\tadr.w %s, %sF%u_JT%u\n", gp_name(tmp), lp, mf->fn_index, jtid);
            fprintf(out, "\tldr.w pc, [%s, %s, lsl #2]\n", gp_name(tmp), gp_name(idx));
            fprintf(out, "\t.p2align 2\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u + 1\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            return;
        }

        case MI_T2_RET:
            fprintf(out, "\tbx lr\n");
            return;

        case MI_T2_TRAP:
            fprintf(out, "\tbl __pir_t2_trap\n");
            return;

        default:
            pir_asm_unexpected_op("thumb2", ins->op);
    }
}

static const char *t2_ld_mn(const MInst *ins) {
    return (ins->width == 1u) ? (ins->is_signed ? "ldrsb" : "ldrb")
         : (ins->width == 2u) ? (ins->is_signed ? "ldrsh" : "ldrh")
                              : "ldr";
}

static const char *t2_st_mn(const MInst *ins) {
    return (ins->width == 1u) ? "strb"
         : (ins->width == 2u) ? "strh" : "str";
}

static bool t2_cmp_select_same_cmp(const MInst *a, const MInst *b) {
    return t2_common_cmp_select_same_cmp(a, b);
}

static bool t2_inst_preserves_flags_and_reg(const MInst *mid, MPReg dst) {
    return t2_common_inst_preserves_flags_and_reg(mid, dst);
}

/* Try to fold `<alu> tmp, ...` + `MI_T2_CMP_SELECT(dr, lhs, rhs, tmp/dr, dr/tmp, cc)`
 * into `[li r12, #imm;] cmp/tst lhs, rhs; it <eff_cc>; <alu><eff_cc>.w dr, ...`
 * when `tmp` is dead after the select. */
static bool t2_try_emit_pred_alu_select(T2AsmCtx *ctx, const MInst *alu, const MInst *sel,
                                        uint64_t live_after_sel) {
    FILE *out = ctx->base.out;
    if (sel->op != MI_T2_CMP_SELECT || sel->op_count < 5u) return false;
    if (sel->ops[3].kind != MOP_PREG || sel->ops[4].kind != MOP_PREG) return false;
    MPReg dr  = sel->ops[0].u.preg;
    MPReg lhs = sel->ops[1].u.preg;
    MPReg tr  = sel->ops[3].u.preg;
    MPReg fr  = sel->ops[4].u.preg;
    bool is_tst = (sel->aux_id2 == 1u);
    if (dr >= 16u || dr == T2_SP || dr == T2_PC) return false;

    if (alu->op_count < 3u || alu->ops[0].kind != MOP_PREG || alu->ops[1].kind != MOP_PREG) {
        return false;
    }
    MPReg tmp = alu->ops[0].u.preg;
    if (tmp >= 16u || tmp == T2_SP || tmp == T2_PC || tmp == dr || tmp == lhs) return false;
    if (sel->ops[2].kind == MOP_PREG) {
        if (tmp == sel->ops[2].u.preg) return false;
    } else if (sel->ops[2].kind == MOP_IMM) {
        uint32_t cv = (uint32_t)sel->ops[2].u.imm;
        uint32_t neg = (uint32_t)(-(int64_t)(int32_t)cv);
        if (is_tst) {
            if (!t2_is_mod_imm(cv)) return false;
        } else if (!t2_is_mod_imm(cv) && !t2_is_mod_imm(neg)) {
            return false;
        }
    } else {
        return false;
    }
    if ((live_after_sel & (UINT64_C(1) << tmp)) != 0u) return false;

    MCond cc = (MCond)sel->aux_id;
    MCond eff_cc;
    if (dr == fr && tr == tmp) {
        eff_cc = cc;
    } else if (dr == tr && fr == tmp) {
        eff_cc = pir_asm_invert_cond(cc);
    } else {
        return false;
    }

    MPReg s1 = alu->ops[1].u.preg;
    if (s1 >= 16u || s1 == T2_SP || s1 == T2_PC) return false;
    const char *cs = pir_asm_arm32_cond_str(eff_cc);

    char rhs_buf[32];
    const char *mn = NULL;
    bool preload_r12 = false;
    uint32_t preload_val = 0u;
    switch ((unsigned)alu->op) {
        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            if (alu->aux_id != 0u || alu->aux_lane2 != 0u || alu->ops[2].kind != MOP_PREG) return false;
            MPReg s2 = alu->ops[2].u.preg;
            if (s2 >= 16u || s2 == T2_SP || s2 == T2_PC) return false;
            mn = (alu->op == MI_T2_ADD) ? "add" : (alu->op == MI_T2_SUB) ? "sub"
               : (alu->op == MI_T2_AND) ? "and" : (alu->op == MI_T2_OR)  ? "orr" : "eor";
            snprintf(rhs_buf, sizeof(rhs_buf), "%s", gp_name(s2));
            break;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)alu->ops[2].u.imm;
            mn = (alu->op == MI_T2_ANDI) ? "and" : (alu->op == MI_T2_ORI) ? "orr" : "eor";
            if (t2_is_mod_imm(imm)) {
                snprintf(rhs_buf, sizeof(rhs_buf), "#%u", (unsigned)imm);
            } else {
                uint32_t cmp_imm = (sel->ops[2].kind == MOP_IMM) ? (uint32_t)sel->ops[2].u.imm : 0u;
                bool cmp_uses_r12 = (sel->ops[2].kind == MOP_IMM) &&
                                    !t2_is_mod_imm(cmp_imm) &&
                                    (is_tst || !t2_is_mod_imm((uint32_t)(-(int64_t)(int32_t)cmp_imm)));
                if (cmp_uses_r12 || dr == T2_R12 || lhs == T2_R12 || s1 == T2_R12 ||
                    (sel->ops[2].kind == MOP_PREG && sel->ops[2].u.preg == T2_R12) ||
                    (live_after_sel & (UINT64_C(1) << 12u)) != 0u) {
                    return false;
                }
                preload_r12 = true;
                preload_val = imm;
                snprintf(rhs_buf, sizeof(rhs_buf), "r12");
            }
            break;
        }
        case MI_T2_ADDI: {
            if (alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)alu->ops[2].u.imm;
            if (s32 == 0 || s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            if (!t2_is_mod_imm(mag)) return false;
            mn = (s32 > 0) ? "add" : "sub";
            snprintf(rhs_buf, sizeof(rhs_buf), "#%u", (unsigned)mag);
            break;
        }
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            if (alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            uint32_t sh = (uint32_t)alu->ops[2].u.imm & 31u;
            if (sh == 0u) return false;
            mn = (alu->op == MI_T2_SHLI) ? "lsl" : (alu->op == MI_T2_LSRI) ? "lsr" : "asr";
            snprintf(rhs_buf, sizeof(rhs_buf), "#%u", (unsigned)sh);
            break;
        }
        default:
            return false;
    }

    if (preload_r12) {
        emit_li32_cached(ctx, T2_R12, preload_val);
    } else if (dr == T2_R12) {
        ctx->r12_valid = false;
    }
    if (is_tst) {
        if (sel->ops[2].kind == MOP_IMM) {
            emit_tst_imm32(ctx, lhs, (uint32_t)sel->ops[2].u.imm);
        } else {
            MPReg rhs = sel->ops[2].u.preg;
            fprintf(out, "\t%s %s, %s\n", (t2_is_lo(lhs) && t2_is_lo(rhs)) ? "tst" : "tst.w",
                    gp_name(lhs), gp_name(rhs));
        }
    } else if (sel->ops[2].kind == MOP_IMM) {
        emit_cmp_imm32(out, lhs, (uint32_t)sel->ops[2].u.imm);
        if (!t2_common_preserves_r12(sel)) ctx->r12_valid = false;
    } else {
        fprintf(out, "\tcmp %s, %s\n", gp_name(lhs), gp_name(sel->ops[2].u.preg));
    }
    fprintf(out, "\tit %s\n\t%s%s.w %s, %s, %s\n",
            cs, mn, cs, gp_name(dr), gp_name(s1), rhs_buf);
    return true;
}

/* Eliminate phi-copy back-edge trampolines (both same-block and single-pred edge-split):
 *   cmp ...; b<cc> exit; [edge:] mov*1..4; b loop  ==>  cmp ...; mov*1..4; b<!cc> loop; [b exit]
 * Safe because Thumb-2 mov rd,rm and vmov.f32/f64 preserve APSR flags, provided none of the
 * copy dsts are live-in to exit and cmp doesn't clobber any copy src. */
static bool t2_try_emit_phi_backedge(T2AsmCtx *ctx, const PirModule *mod, const MFunc *mf,
                                     const MBlock *blk, uint32_t b, uint32_t next_live,
                                     const uint64_t *live_in, uint32_t j, uint32_t nxt,
                                     uint8_t *skip, PirDwarfLocState *loc_st,
                                     bool is_elided_cmp, MCond elided_cc, uint32_t elided_t_raw) {
    uint32_t ninst = blk->insts.len;
    const MInst *ins = &blk->insts.data[j];
    uint32_t cond_tgt = 0u;
    uint64_t clob_mask = 0u;
    if (is_elided_cmp) {
        cond_tgt = redir_blk(ctx, elided_t_raw);
    } else {
        uint8_t tgt_idx = 0u;
        if (ins->op == MI_T2_FBC || !arm_is_cond_br(ins->op, &tgt_idx) ||
            ins->op_count <= tgt_idx || ins->ops[tgt_idx].kind != MOP_BLOCK) {
            return false;
        }
        cond_tgt  = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
        clob_mask = t2_common_cond_cmp_clobber_mask(ins);
    }
    if (cond_tgt <= b || cond_tgt >= mf->blocks.len) return false;

    /* Determine whether the phi-copy trampoline is:
     *   (a) inline in `blk` (starting at `nxt`) when `cond_tgt` is exit,
     *   (b) in a dedicated single-pred edge-split block on the fallthrough/uncond path, or
     *   (c) in `cond_tgt` itself (single-pred edge-split block) with exit on fallthrough/uncond path! */
    const MBlock *copy_blk = blk;
    uint32_t copy_start = nxt;
    uint32_t copy_end_n = ninst;
    uint32_t edge_blk   = UINT32_MAX;
    uint32_t exit_blk   = cond_tgt;
    bool consume_nxt_br = false;
    bool invert_loop_cc = true;

    if (nxt == ninst) {
        if (next_live < mf->blocks.len && next_live > b && next_live != cond_tgt &&
            (!ctx->blk_skip || !ctx->blk_skip[next_live]) &&
            mf->blocks.data[next_live].preds.len == 1u &&
            mf->blocks.data[next_live].preds.data[0] == b) {
            edge_blk = next_live;
        } else if (next_live < mf->blocks.len && next_live != cond_tgt &&
                   (!ctx->blk_skip || !ctx->blk_skip[cond_tgt]) &&
                   mf->blocks.data[cond_tgt].preds.len == 1u &&
                   mf->blocks.data[cond_tgt].preds.data[0] == b) {
            edge_blk       = cond_tgt;
            exit_blk       = next_live;
            invert_loop_cc = false;
        } else {
            return false;
        }
    } else if (blk->insts.data[nxt].op == MI_T2_B &&
               blk->insts.data[nxt].op_count >= 1u &&
               blk->insts.data[nxt].ops[0].kind == MOP_BLOCK) {
        uint32_t after_nxt = nxt + 1u;
        while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
        if (after_nxt == ninst) {
            uint32_t cand = redir_blk(ctx, blk->insts.data[nxt].ops[0].u.block_id);
            if (cand < mf->blocks.len && cand > b && cand != cond_tgt &&
                (!ctx->blk_skip || !ctx->blk_skip[cand]) &&
                mf->blocks.data[cand].preds.len == 1u &&
                mf->blocks.data[cand].preds.data[0] == b) {
                edge_blk = cand;
                consume_nxt_br = true;
            } else if (cand < mf->blocks.len && cand != cond_tgt &&
                       (!ctx->blk_skip || !ctx->blk_skip[cond_tgt]) &&
                       mf->blocks.data[cond_tgt].preds.len == 1u &&
                       mf->blocks.data[cond_tgt].preds.data[0] == b) {
                edge_blk       = cond_tgt;
                exit_blk       = cand;
                consume_nxt_br = true;
                invert_loop_cc = false;
            }
        }
    }

    if (edge_blk != UINT32_MAX) {
        copy_blk   = &mf->blocks.data[edge_blk];
        copy_start = 0u;
        copy_end_n = copy_blk->insts.len;
    }

    uint32_t ncopy = 0u;
    uint64_t dst_mask = 0u, use_mask = 0u;
    uint32_t p = copy_start;
    while (p < copy_end_n) {
        if ((edge_blk == UINT32_MAX && skip[p]) || copy_blk->insts.data[p].op == MI_NOP) {
            p++;
            continue;
        }
        const MInst *ci = &copy_blk->insts.data[p];
        bool is_gp_cp = (ci->op == MI_T2_MOV && ci->op_count == 2u &&
                         ci->ops[0].kind == MOP_PREG && ci->ops[1].kind == MOP_PREG &&
                         ci->ops[0].u.preg < 16u && ci->ops[0].u.preg != T2_SP &&
                         ci->ops[0].u.preg != T2_PC);
        bool is_fp_cp = (ci->op == MI_T2_VMOV_F && ci->op_count == 2u &&
                         ci->ops[0].kind == MOP_PREG && ci->ops[1].kind == MOP_PREG);
        if (!is_gp_cp && !is_fp_cp) break;
        MPReg d = ci->ops[0].u.preg, s = ci->ops[1].u.preg;
        if (d != s) {
            if (ncopy >= 4u) return false;
            bool wfp = (is_fp_cp && ci->width == 8u);
            dst_mask |= arm_preg_bit(d, wfp);
            use_mask |= arm_preg_bit(s, wfp);
            ncopy++;
        }
        p++;
    }
    if (ncopy == 0u || p >= copy_end_n) return false;
    const MInst *tail_b = &copy_blk->insts.data[p];
    if (tail_b->op != MI_T2_B || tail_b->op_count < 1u || tail_b->ops[0].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t after_b = p + 1u;
    while (after_b < copy_end_n && (edge_blk == UINT32_MAX ? skip[after_b] != 0u : copy_blk->insts.data[after_b].op == MI_NOP)) {
        after_b++;
    }
    if (after_b != copy_end_n) return false;

    uint32_t loop_blk = redir_blk(ctx, tail_b->ops[0].u.block_id);
    if (loop_blk > b) return false;
    if ((dst_mask & live_in[exit_blk]) != 0u) return false;
    if ((clob_mask & use_mask) != 0u) return false;

    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    MCond cc = elided_cc;
    if (!is_elided_cmp) {
        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, loc_st, ins->loc_idx);
        t2_emit_cond_cmp(out, ins, &cc);
    }
    for (uint32_t q = copy_start; q < p; ++q) {
        if (edge_blk == UINT32_MAX && skip[q]) continue;
        if (copy_blk->insts.data[q].op == MI_NOP) continue;
        emit_inst(ctx, mf, &copy_blk->insts.data[q]);
        if (edge_blk == UINT32_MAX) skip[q] = 1u;
    }
    MCond loop_cc = invert_loop_cc ? pir_asm_invert_cond(cc) : cc;
    fprintf(out, "\tb%s %sF%u_B%u\n",
            pir_asm_arm32_cond_str(loop_cc), lp, mf->fn_index, loop_blk);
    ctx->r12_valid = false;

    uint32_t fall_blk = next_live;
    if (edge_blk != UINT32_MAX) {
        if (ctx->blk_skip) ctx->blk_skip[edge_blk] = true;
        if (consume_nxt_br) skip[nxt] = 1u;
        if (edge_blk == next_live) {
            fall_blk = next_live + 1u;
            while (fall_blk < mf->blocks.len && ctx->blk_skip && ctx->blk_skip[fall_blk]) {
                fall_blk++;
            }
        }
    } else {
        skip[p] = 1u;
    }
    if (exit_blk != fall_blk) {
        fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, exit_blk);
    }
    return true;
}

/* Emit a single Thumb-2 instruction predicated with condition `cs` inside an
 * IT block (unified syntax: condition suffix, never flag-setting `s` suffix,
 * and never eliding via r12 cache). Must match t2_common_it_inst_slots() 1:1. */
static void t2_emit_inst_in_it(FILE *out, const MInst *ins, const char *cs) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;
        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov%s %s, %s\n", cs, gp_name(d), gp_name(s));
            return;
        }
        case MI_T2_LI: {
            MPReg d = ins->ops[0].u.preg;
            uint32_t val = (uint32_t)ins->ops[1].u.imm;
            if (val <= 255u && t2_is_lo(d)) {
                fprintf(out, "\tmov%s %s, #%u\n", cs, gp_name(d), (unsigned)val);
            } else if (t2_is_mod_imm(val)) {
                fprintf(out, "\tmov%s.w %s, #%u\n", cs, gp_name(d), (unsigned)val);
            } else if (t2_is_mod_imm(~val)) {
                fprintf(out, "\tmvn%s.w %s, #%u\n", cs, gp_name(d), (unsigned)(~val));
            } else {
                fprintf(out, "\tmovw%s %s, #%u\n", cs, gp_name(d), (unsigned)(val & 0xFFFFu));
            }
            return;
        }
        case MI_T2_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = t2_ld_mn(ins);
            if (disp == 0) fprintf(out, "\t%s%s %s, [%s]\n", mn, cs, gp_name(dst), gp_name(base));
            else           fprintf(out, "\t%s%s %s, [%s, #%" PRId64 "]\n", mn, cs, gp_name(dst), gp_name(base), disp);
            return;
        }
        case MI_T2_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *mn = t2_st_mn(ins);
            if (disp == 0) fprintf(out, "\t%s%s %s, [%s]\n", mn, cs, gp_name(src), gp_name(base));
            else           fprintf(out, "\t%s%s %s, [%s, #%" PRId64 "]\n", mn, cs, gp_name(src), gp_name(base), disp);
            return;
        }
        case MI_T2_LD_IDX: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = t2_ld_mn(ins);
            if (sh == 0u) fprintf(out, "\t%s%s %s, [%s, %s]\n", mn, cs, gp_name(dst), gp_name(base), gp_name(idx));
            else          fprintf(out, "\t%s%s.w %s, [%s, %s, lsl #%u]\n", mn, cs, gp_name(dst), gp_name(base), gp_name(idx), sh);
            return;
        }
        case MI_T2_ST_IDX: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm;
            const char *mn = t2_st_mn(ins);
            if (sh == 0u) fprintf(out, "\t%s%s %s, [%s, %s]\n", mn, cs, gp_name(src), gp_name(base), gp_name(idx));
            else          fprintf(out, "\t%s%s.w %s, [%s, %s, lsl #%u]\n", mn, cs, gp_name(src), gp_name(base), gp_name(idx), sh);
            return;
        }
        case MI_T2_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *sh = t2_shift_name(ins->aux_id);
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\tadd%s.w %s, %s, %s, %s #%u\n",
                        cs, gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
                fprintf(out, "\tadd%s %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
            } else if (d == a) {
                fprintf(out, "\tadd%s %s, %s\n", cs, gp_name(d), gp_name(b));
            } else if (d == b) {
                fprintf(out, "\tadd%s %s, %s\n", cs, gp_name(d), gp_name(a));
            } else {
                fprintf(out, "\tadd%s.w %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }
        case MI_T2_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->aux_id == 7u && ins->aux_width > 0u) {
                fprintf(out, "\trsb%s.w %s, %s, %s, lsl #%u\n",
                        cs, gp_name(d), gp_name(a), gp_name(b), (unsigned)ins->aux_width);
                return;
            }
            const char *sh = t2_shift_name(ins->aux_id);
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\tsub%s.w %s, %s, %s, %s #%u\n",
                        cs, gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b)) {
                fprintf(out, "\tsub%s %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
            } else {
                fprintf(out, "\tsub%s.w %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }
        case MI_T2_ADDI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 1u) {
                fprintf(out, "\trsb%s.w %s, %s, #%u\n",
                        cs, gp_name(d), gp_name(s), (unsigned)(uint32_t)ins->ops[2].u.imm);
                return;
            }
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            if (s32 == 0) {
                if (d != s) fprintf(out, "\tmov%s %s, %s\n", cs, gp_name(d), gp_name(s));
                return;
            }
            if (t2_is_lo(d) && t2_is_lo(s)) {
                if (s32 > 0 && s32 <= 7) {
                    fprintf(out, "\tadd%s %s, %s, #%d\n", cs, gp_name(d), gp_name(s), s32);
                    return;
                }
                if (s32 < 0 && s32 >= -7) {
                    fprintf(out, "\tsub%s %s, %s, #%d\n", cs, gp_name(d), gp_name(s), -s32);
                    return;
                }
                if (d == s && s32 > 0 && s32 <= 255) {
                    fprintf(out, "\tadd%s %s, #%d\n", cs, gp_name(d), s32);
                    return;
                }
                if (d == s && s32 < 0 && s32 >= -255) {
                    fprintf(out, "\tsub%s %s, #%d\n", cs, gp_name(d), -s32);
                    return;
                }
            }
            if (s32 > 0 && s32 <= 4095) {
                fprintf(out, "\taddw%s %s, %s, #%d\n", cs, gp_name(d), gp_name(s), s32);
            } else if (s32 < 0 && s32 >= -4095) {
                fprintf(out, "\tsubw%s %s, %s, #%d\n", cs, gp_name(d), gp_name(s), -s32);
            } else if (s32 > 0) {
                fprintf(out, "\tadd%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)(uint32_t)s32);
            } else {
                uint32_t mag = (uint32_t)(-(int64_t)s32);
                fprintf(out, "\tsub%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)mag);
            }
            return;
        }
        case MI_T2_NEG: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (t2_is_lo(d) && t2_is_lo(s)) {
                fprintf(out, "\trsb%s %s, %s, #0\n", cs, gp_name(d), gp_name(s));
            } else {
                fprintf(out, "\trsb%s.w %s, %s, #0\n", cs, gp_name(d), gp_name(s));
            }
            return;
        }
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *sh = t2_shift_name(ins->aux_id);
            if (ins->op == MI_T2_AND && ins->aux_lane2 == 1u) {
                if (sh != NULL && ins->aux_width > 0u) {
                    fprintf(out, "\tbic%s.w %s, %s, %s, %s #%u\n",
                            cs, gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
                } else if (d == a && t2_is_lo(d) && t2_is_lo(b)) {
                    fprintf(out, "\tbic%s %s, %s\n", cs, gp_name(d), gp_name(b));
                } else {
                    fprintf(out, "\tbic%s.w %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
                }
                return;
            }
            const char *mn = (ins->op == MI_T2_AND) ? "and"
                           : (ins->op == MI_T2_OR)  ? "orr" : "eor";
            if (sh != NULL && ins->aux_width > 0u) {
                fprintf(out, "\t%s%s.w %s, %s, %s, %s #%u\n",
                        mn, cs, gp_name(d), gp_name(a), gp_name(b), sh, (unsigned)ins->aux_width);
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b) && (d == a || d == b)) {
                MPReg other = (d == a) ? b : a;
                fprintf(out, "\t%s%s %s, %s\n", mn, cs, gp_name(d), gp_name(other));
            } else {
                fprintf(out, "\t%s%s.w %s, %s, %s\n", mn, cs, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->op == MI_T2_ANDI) {
                if (imm == 0xFFu) {
                    fprintf(out, "\tuxtb%s%s %s, %s\n", cs,
                            (t2_is_lo(d) && t2_is_lo(s)) ? "" : ".w", gp_name(d), gp_name(s));
                } else if (imm == 0xFFFFu) {
                    fprintf(out, "\tuxth%s%s %s, %s\n", cs,
                            (t2_is_lo(d) && t2_is_lo(s)) ? "" : ".w", gp_name(d), gp_name(s));
                } else if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\tand%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)imm);
                } else if (t2_is_mod_imm(~imm)) {
                    fprintf(out, "\tbic%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)(~imm));
                } else {
                    uint32_t w = 0u, t = imm;
                    while (t != 0u) { w++; t >>= 1u; }
                    fprintf(out, "\tubfx%s %s, %s, #0, #%u\n", cs, gp_name(d), gp_name(s), w);
                }
            } else if (ins->op == MI_T2_ORI) {
                if (t2_is_mod_imm(imm)) {
                    fprintf(out, "\torr%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)imm);
                } else {
                    fprintf(out, "\torn%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)(~imm));
                }
            } else {
                if (imm == 0xFFFFFFFFu) {
                    fprintf(out, "\tmvn%s%s %s, %s\n", cs,
                            (t2_is_lo(d) && t2_is_lo(s)) ? "" : ".w", gp_name(d), gp_name(s));
                } else {
                    fprintf(out, "\teor%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), (unsigned)imm);
                }
            }
            return;
        }
        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            bool is_ror = (ins->op == MI_T2_LSR && ins->aux_id == 1u);
            const char *mn = is_ror ? "ror"
                           : (ins->op == MI_T2_SHL) ? "lsl"
                           : (ins->op == MI_T2_LSR) ? "lsr" : "asr";
            if (d == a && t2_is_lo(d) && t2_is_lo(b)) {
                fprintf(out, "\t%s%s %s, %s\n", mn, cs, gp_name(d), gp_name(b));
            } else {
                fprintf(out, "\t%s%s.w %s, %s, %s\n", mn, cs, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }
        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            bool is_ror = (ins->op == MI_T2_LSRI && ins->aux_id == 1u);
            if (sh == 0u) {
                if (d != s) fprintf(out, "\tmov%s %s, %s\n", cs, gp_name(d), gp_name(s));
            } else if (is_ror) {
                fprintf(out, "\tror%s.w %s, %s, #%u\n", cs, gp_name(d), gp_name(s), sh);
            } else {
                const char *mn = (ins->op == MI_T2_SHLI) ? "lsl"
                               : (ins->op == MI_T2_LSRI) ? "lsr" : "asr";
                const char *suf = (t2_is_lo(d) && t2_is_lo(s)) ? "" : ".w";
                fprintf(out, "\t%s%s%s %s, %s, #%u\n", mn, cs, suf, gp_name(d), gp_name(s), sh);
            }
            return;
        }
        case MI_T2_EXT: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            const char *suf = (t2_is_lo(d) && t2_is_lo(s)) ? "" : ".w";
            const char *mn = (ins->width == 1u)
                             ? (ins->is_signed ? "sxtb" : "uxtb")
                             : (ins->is_signed ? "sxth" : "uxth");
            fprintf(out, "\t%s%s%s %s, %s\n", mn, cs, suf, gp_name(d), gp_name(s));
            return;
        }
        case MI_T2_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->aux_id == 1u) {
                fprintf(out, "\tsmmul%s %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
            } else if (t2_is_lo(d) && t2_is_lo(a) && t2_is_lo(b) && (d == a || d == b)) {
                MPReg other = (d == a) ? b : a;
                fprintf(out, "\tmul%s %s, %s, %s\n", cs, gp_name(d), gp_name(other), gp_name(d));
            } else {
                fprintf(out, "\tmul%s %s, %s, %s\n", cs, gp_name(d), gp_name(a), gp_name(b));
            }
            return;
        }
        case MI_T2_MLA:
            fprintf(out, "\t%s%s %s, %s, %s, %s\n",
                    (ins->aux_id == 1u) ? "smlabb" : "mla", cs,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;
        case MI_T2_MLS:
            fprintf(out, "\tmls%s %s, %s, %s, %s\n", cs,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg),
                    gp_name(ins->ops[2].u.preg), gp_name(ins->ops[3].u.preg));
            return;
        case MI_T2_BITOP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 0u) {
                fprintf(out, "\tclz%s %s, %s\n", cs, gp_name(d), gp_name(s));
            } else if (ins->aux_id == 2u) {
                fprintf(out, "\trev%s%s %s, %s\n", cs,
                        (t2_is_lo(d) && t2_is_lo(s)) ? "" : ".w", gp_name(d), gp_name(s));
            } else if (ins->aux_id == 3u) {
                fprintf(out, "\trbit%s %s, %s\n", cs, gp_name(d), gp_name(s));
            } else if (ins->aux_id == 5u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                fprintf(out, "\tubfx%s %s, %s, #%u, #%u\n", cs, gp_name(d), gp_name(s),
                        imm & 0xFFu, (imm >> 8u) & 0xFFu);
            } else if (ins->aux_id == 6u) {
                fprintf(out, "\tusat%s %s, #%u, %s\n", cs, gp_name(d),
                        (uint32_t)ins->ops[2].u.imm, gp_name(s));
            } else {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t sat = imm & 0xFFu;
                uint32_t sh  = (imm >> 8u) & 0x1Fu;
                if (sh != 0u) fprintf(out, "\tssat%s %s, #%u, %s, asr #%u\n", cs, gp_name(d), sat, gp_name(s), sh);
                else          fprintf(out, "\tssat%s %s, #%u, %s\n", cs, gp_name(d), sat, gp_name(s));
            }
            return;
        }
        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                if (ins->width == 8u) fprintf(out, "\tvmov%s.f64 d%u, d%u\n", cs, t2_reg_num(d), t2_reg_num(s));
                else                  fprintf(out, "\tvmov%s.f32 s%u, s%u\n", cs, t2_s_reg(d), t2_s_reg(s));
            }
            return;
        }
        case MI_T2_VLD:
        case MI_T2_VST: {
            const char *mn = (ins->op == MI_T2_VLD) ? "vldr" : "vstr";
            MPReg vr = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) fprintf(out, "\t%s%s.64 d%u, [%s, #%" PRId64 "]\n", mn, cs, t2_reg_num(vr), gp_name(base), disp);
            else                  fprintf(out, "\t%s%s.32 s%u, [%s, #%" PRId64 "]\n", mn, cs, t2_s_reg(vr), gp_name(base), disp);
            return;
        }
        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL: {
            const char *mn = (ins->op == MI_T2_FADD) ? "vadd"
                           : (ins->op == MI_T2_FSUB) ? "vsub" : "vmul";
            if (ins->width == 8u) {
                fprintf(out, "\t%s%s.f64 d%u, d%u, d%u\n", mn, cs,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg),
                        t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\t%s%s.f32 s%u, s%u, s%u\n", mn, cs,
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg),
                        t2_s_reg(ins->ops[2].u.preg));
            }
            return;
        }
        case MI_T2_FMADD: {
            static const char *const FMA_MN[4] = { "vfma", "vfms", "vfnma", "vfnms" };
            const char *mn = FMA_MN[ins->aux_id & 3u];
            if (ins->width == 8u) {
                fprintf(out, "\t%s%s.f64 d%u, d%u, d%u\n", mn, cs,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg),
                        t2_reg_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\t%s%s.f32 s%u, s%u, s%u\n", mn, cs,
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg),
                        t2_s_reg(ins->ops[2].u.preg));
            }
            return;
        }
        case MI_T2_FNEG:
        case MI_T2_FABS: {
            const char *mn = (ins->op == MI_T2_FNEG) ? "vneg" : "vabs";
            if (ins->width == 8u) {
                fprintf(out, "\t%s%s.f64 d%u, d%u\n", mn, cs,
                        t2_reg_num(ins->ops[0].u.preg), t2_reg_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\t%s%s.f32 s%u, s%u\n", mn, cs,
                        t2_s_reg(ins->ops[0].u.preg), t2_s_reg(ins->ops[1].u.preg));
            }
            return;
        }
        default:
            abort();
    }
}

static bool t2_try_emit_it_cfg(T2AsmCtx *ctx, const PirModule *mod, const MFunc *mf,
                               const uint32_t *pred_cnt, uint32_t b, uint32_t next_live,
                               uint32_t j, uint32_t nxt, uint8_t *skip, PirDwarfLocState *loc_st,
                               bool is_elided_cmp, MCond elided_cc, uint32_t elided_t_raw) {
    T2ItCfgPlan plan;
    if (!t2_common_match_it_cfg(mf, ctx->blk_redir, ctx->blk_skip, pred_cnt,
                                b, next_live, j, nxt, skip,
                                is_elided_cmp, elided_cc, elided_t_raw, &plan)) {
        return false;
    }

    FILE *out = ctx->base.out;
    const MInst *ins = &mf->blocks.data[b].insts.data[j];
    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, loc_st, ins->loc_idx);
    if (!is_elided_cmp) {
        MCond dummy_cc = MCOND_EQ;
        t2_emit_cond_cmp(out, ins, &dummy_cc);
    }

    char it_mn[6];
    t2_common_it_mnemonic(plan.total_slots, plan.slot_is_then, it_mn);
    const char *cs1 = pir_asm_arm32_cond_str(plan.first_cond);
    const char *cs2 = pir_asm_arm32_cond_str(pir_asm_invert_cond(plan.first_cond));
    fprintf(out, "\t%s %s\n", it_mn, cs1);

    const MBlock *ab1 = &mf->blocks.data[plan.arm1_blk];
    for (uint32_t k = 0u; k < ab1->insts.len; ++k) {
        const MInst *ai = &ab1->insts.data[k];
        if (ai->op == MI_NOP) continue;
        if (ai->op == MI_T2_B) break;
        t2_emit_inst_in_it(out, ai, cs1);
    }
    ctx->blk_skip[plan.arm1_blk] = true;

    if (plan.is_diamond) {
        const MBlock *ab2 = &mf->blocks.data[plan.arm2_blk];
        for (uint32_t k = 0u; k < ab2->insts.len; ++k) {
            const MInst *ai = &ab2->insts.data[k];
            if (ai->op == MI_NOP) continue;
            if (ai->op == MI_T2_B) break;
            t2_emit_inst_in_it(out, ai, cs2);
        }
        ctx->blk_skip[plan.arm2_blk] = true;
    }
    if (plan.consume_nxt_br) skip[nxt] = 1u;
    ctx->r12_valid = false;
    return true;
}

/* Check if a zero-frame function pushes {pad, lr} solely for direct tail calls
 * (e.g. crc16 -> crcu16) so push/pop can be completely elided in favor of b.w sym. */
static bool t2_can_elide_tail_frame(const MFunc *mf, uint32_t *out_ret_mask) {
    if (mf->local_frame_size != 0u || mf->max_out_args_bytes != 0u ||
        mf->is_variadic || mf->has_alloca_dyn ||
        mf->used_callee_gp_mask != 0u || mf->used_callee_fp_mask != 0u ||
        mf->blocks.len == 0u) {
        return false;
    }
    const MBlock *b0 = &mf->blocks.data[0];
    if (b0->insts.len == 0u || b0->insts.data[0].op != MI_T2_PUSH) return false;
    uint32_t push_mask = (uint32_t)b0->insts.data[0].ops[0].u.imm;
    if ((push_mask & (1u << 14u)) == 0u) return false;
    uint32_t ret_mask = (push_mask & ~(1u << 14u)) | (1u << 15u);
    uint32_t forbid = push_mask | (1u << 13u) | (1u << 14u);
    uint32_t call_cnt = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (b == 0u && j == 0u) continue;
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_POP) {
                if (j + 1u != blk->insts.len || (uint32_t)ins->ops[0].u.imm != ret_mask) return false;
                continue;
            }
            if (ins->op == MI_T2_CALL) {
                if (ins->op_count < 1u || ins->ops[0].kind != MOP_SYM || ins->ops[0].u.sym.is_tls) {
                    return false;
                }
                if (j + 2u != blk->insts.len || blk->insts.data[j + 1u].op != MI_T2_POP ||
                    (uint32_t)blk->insts.data[j + 1u].ops[0].u.imm != ret_mask) {
                    return false;
                }
                call_cnt++;
                continue;
            }
            if (ins->op == MI_T2_CALL_IND || ins->op == MI_T2_TRAP ||
                ins->op == MI_T2_PUSH || ins->op == MI_T2_VPUSH ||
                ins->op == MI_T2_VPOP || ins->op == MI_T2_ADJ_SP) {
                return false;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg < 16u &&
                    (forbid & (1u << ins->ops[k].u.preg)) != 0u) {
                    return false;
                }
            }
        }
    }
    if (call_cnt == 0u) return false;
    *out_ret_mask = ret_mask;
    return true;
}

static bool t2_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    T2AsmCtx *ctx = (T2AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    if (!blk_skip && nb > 0u) {
        blk_skip = (bool *)calloc((size_t)nb, sizeof(bool));
        if (!blk_skip) abort();
    }
    ctx->blk_redir = blk_redir;
    ctx->blk_skip  = blk_skip;

    uint32_t *pred_cnt = t2_common_compute_pred_counts(mf, blk_redir, blk_skip);
    uint64_t *live_in = t2_common_compute_live_in(mf);
    uint32_t tail_ret_mask = 0u;
    bool elide_tail_frame = t2_can_elide_tail_frame(mf, &tail_ret_mask);
    bool can_tail_call = (mf->local_frame_size == 0u && mf->max_out_args_bytes == 0u &&
                          !mf->is_variadic && !mf->has_alloca_dyn);

    pir_asm_emit_func_prologue(out, mod, target, mf, 1u, "%", pir_asm_arm32_needs_sym_quote);

    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        ctx->cur_blk   = b;
        ctx->r12_valid = false;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) {
            fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        }
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        uint32_t ninst = blk->insts.len;
        uint8_t skip_buf[256];
        uint8_t *skip = skip_buf;
        uint64_t live_after_buf[256];
        uint64_t *live_after = live_after_buf;
        if (ninst > 256u) {
            skip = (uint8_t *)calloc((size_t)ninst, sizeof(uint8_t));
            live_after = (uint64_t *)malloc((size_t)ninst * sizeof(uint64_t));
            if (!skip || !live_after) abort();
        } else if (ninst > 0u) {
            memset(skip_buf, 0, (size_t)ninst);
        }
        if (ninst > 0u) {
            uint64_t live = 0u;
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                uint32_t sb = blk->succs.data[s];
                if (sb < nb) live |= live_in[sb];
            }
            for (uint32_t k = ninst; k-- > 0u; ) {
                live_after[k] = live;
                live = t2_common_live_step_inst(&blk->insts.data[k], live);
            }
        }

        uint32_t elide_br_idx = UINT32_MAX;
        MCond    elide_br_cc  = MCOND_EQ;
        uint32_t elide_br_raw = 0u;

        for (uint32_t j = 0u; j < ninst; ++j) {
            if (skip[j]) continue;
            const MInst *ins = &blk->insts.data[j];

            if (elide_tail_frame && b == 0u && j == 0u && ins->op == MI_T2_PUSH) {
                continue;
            }

            uint32_t nxt = j + 1u;
            while (nxt < ninst && skip[nxt]) nxt++;

            /* Peephole 0a: Dead pure GP def (LI / MOV / EXT whose dst is dead immediately after). */
            if ((ins->op == MI_T2_LI || ins->op == MI_T2_MOV || ins->op == MI_T2_EXT) &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG) {
                MPReg dr = ins->ops[0].u.preg;
                if (dr < 16u && dr != T2_SP && dr != T2_PC &&
                    (live_after[j] & (UINT64_C(1) << dr)) == 0u) {
                    continue;
                }
            }

            /* Peephole 0b: Dead uxtb rd, rs before byte store strb rd, [...] when rd is dead after. */
            if (elide_br_idx == UINT32_MAX && ins->op == MI_T2_EXT &&
                ins->width == 1u && !ins->is_signed && nxt < ninst &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                const MInst *st = &blk->insts.data[nxt];
                if (d < 16u && s < 16u && s != T2_SP && s != T2_PC &&
                    (st->op == MI_T2_ST || st->op == MI_T2_ST_IDX) && st->width == 1u &&
                    st->ops[0].u.preg == d && st->ops[1].u.preg != d &&
                    (st->op == MI_T2_ST || st->ops[2].u.preg != d) &&
                    (live_after[nxt] & (UINT64_C(1) << d)) == 0u) {
                    MInst st2 = *st;
                    st2.ops[0].u.preg = s;
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, st->loc_idx);
                    emit_inst(ctx, mf, &st2);
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Peephole 0c: Fold LSLI idx, src, #1..3 into immediately following unshifted LD_IDX/ST_IDX. */
            if (elide_br_idx == UINT32_MAX && ins->op == MI_T2_SHLI && ins->aux_id == 0u &&
                nxt < ninst && ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
                const MInst *mem = &blk->insts.data[nxt];
                if (sh >= 1u && sh <= 3u && d < 16u && s < 16u &&
                    s != T2_SP && s != T2_PC &&
                    (mem->op == MI_T2_LD_IDX || mem->op == MI_T2_ST_IDX) &&
                    mem->op_count >= 4u && mem->ops[3].kind == MOP_IMM &&
                    mem->ops[3].u.imm == 0 && mem->ops[2].u.preg == d &&
                    mem->ops[1].u.preg != d &&
                    (mem->op == MI_T2_LD_IDX || mem->ops[0].u.preg != d) &&
                    ((live_after[nxt] & (UINT64_C(1) << d)) == 0u ||
                     (mem->op == MI_T2_LD_IDX && mem->ops[0].u.preg == d))) {
                    MInst mem2 = *mem;
                    mem2.ops[2].u.preg = s;
                    mem2.ops[3].u.imm  = (int64_t)sh;
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, mem->loc_idx);
                    emit_inst(ctx, mf, &mem2);
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Peephole 0d: Predicated ALU inside IT block for `<alu> tmp, ...; CMP_SELECT(dr, ..., tmp/dr)`. */
            if (elide_br_idx == UINT32_MAX && nxt < ninst &&
                blk->insts.data[nxt].op == MI_T2_CMP_SELECT &&
                t2_try_emit_pred_alu_select(ctx, ins, &blk->insts.data[nxt], live_after[nxt])) {
                skip[nxt] = 1u;
                continue;
            }

            if (j == elide_br_idx) {
                /* Deferred branch whose cmp #0 was elided by an earlier flag-setting adds/subs. */
                elide_br_idx = UINT32_MAX;
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                if (t2_try_emit_phi_backedge(ctx, mod, mf, blk, b, next_live, live_in,
                                             j, nxt, skip, &loc_st, true, elide_br_cc, elide_br_raw)) {
                    continue;
                }
                if (t2_try_emit_it_cfg(ctx, mod, mf, pred_cnt, b, next_live,
                                       j, nxt, skip, &loc_st, true, elide_br_cc, elide_br_raw)) {
                    continue;
                }
                uint32_t t_blk = redir_blk(ctx, elide_br_raw);
                uint32_t after_nxt = (nxt < ninst) ? (nxt + 1u) : ninst;
                while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
                if (nxt < ninst && after_nxt == ninst &&
                    blk->insts.data[nxt].op == MI_T2_B &&
                    blk->insts.data[nxt].op_count >= 1u &&
                    blk->insts.data[nxt].ops[0].kind == MOP_BLOCK) {
                    uint32_t f_blk = redir_blk(ctx, blk->insts.data[nxt].ops[0].u.block_id);
                    if (t_blk == next_live) {
                        if (f_blk != next_live) {
                            fprintf(out, "\tb%s %sF%u_B%u\n",
                                    pir_asm_arm32_cond_str(pir_asm_invert_cond(elide_br_cc)),
                                    lp, mf->fn_index, f_blk);
                        }
                        skip[nxt] = 1u;
                        continue;
                    }
                    if (t_blk > b && f_blk <= b) {
                        fprintf(out, "\tb%s %sF%u_B%u\n",
                                pir_asm_arm32_cond_str(pir_asm_invert_cond(elide_br_cc)),
                                lp, mf->fn_index, f_blk);
                        fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, t_blk);
                        skip[nxt] = 1u;
                        continue;
                    }
                }
                fprintf(out, "\tb%s %sF%u_B%u\n",
                        pir_asm_arm32_cond_str(elide_br_cc), lp, mf->fn_index, t_blk);
                continue;
            }

            /* Peephole A: Pre-increment ADDI rn, rn, #k + LD/ST rd, [rn, #-k] -> post-inc [rn], #k! */
            if (elide_br_idx == UINT32_MAX && ins->op == MI_T2_ADDI && ins->aux_id == 0u && nxt < ninst &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                MPReg rn = ins->ops[0].u.preg;
                int64_t k = ins->ops[2].u.imm;
                const MInst *ins1 = &blk->insts.data[nxt];
                if (rn != T2_SP && rn != T2_PC && k >= -255 && k <= 255 && k != 0 &&
                    (ins1->op == MI_T2_LD || ins1->op == MI_T2_ST) &&
                    ins1->ops[1].u.preg == rn && ins1->ops[2].u.imm == -k) {
                    MPReg vr = ins1->ops[0].u.preg;
                    if (vr != rn && vr != T2_SP && vr != T2_PC) {
                        const char *mn = (ins1->op == MI_T2_LD) ? t2_ld_mn(ins1) : t2_st_mn(ins1);
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins1->loc_idx);
                        fprintf(out, "\t%s %s, [%s], #%" PRId64 "\n", mn, gp_name(vr), gp_name(rn), k);
                        if (rn == T2_R12 || (ins1->op == MI_T2_LD && vr == T2_R12)) ctx->r12_valid = false;
                        skip[nxt] = 1u;
                        continue;
                    }
                }
            }

            /* Peephole B: Zero-offset LD/ST/VLD/VST + later ADDI rn, rn, #k in same block
             * -> single post-increment instruction! */
            if (elide_br_idx == UINT32_MAX &&
                (ins->op == MI_T2_LD || ins->op == MI_T2_ST ||
                 ins->op == MI_T2_VLD || ins->op == MI_T2_VST) &&
                ins->ops[2].u.imm == 0) {
                MPReg rn = ins->ops[1].u.preg;
                MPReg vr = ins->ops[0].u.preg;
                bool is_fp = (ins->op == MI_T2_VLD || ins->op == MI_T2_VST);
                bool regs_ok = (rn != T2_R11 && rn != T2_R12 && rn != T2_SP && rn != T2_PC) &&
                               (is_fp || (vr != rn && vr != T2_SP && vr != T2_PC));
                if (regs_ok) {
                    bool folded = false;
                    for (uint32_t m = j + 1u; m < ninst; ++m) {
                        if (skip[m]) continue;
                        const MInst *cand = &blk->insts.data[m];
                        if (cand->op == MI_T2_ADDI && cand->aux_id == 0u && cand->op_count >= 3u &&
                            cand->ops[0].kind == MOP_PREG && cand->ops[1].kind == MOP_PREG &&
                            cand->ops[0].u.preg == rn && cand->ops[1].u.preg == rn) {
                            int64_t k = cand->ops[2].u.imm;
                            if (!is_fp && k >= -255 && k <= 255 && k != 0) {
                                const char *mn = (ins->op == MI_T2_LD) ? t2_ld_mn(ins) : t2_st_mn(ins);
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                fprintf(out, "\t%s %s, [%s], #%" PRId64 "\n", mn, gp_name(vr), gp_name(rn), k);
                                if (ins->op == MI_T2_LD && vr == T2_R12) ctx->r12_valid = false;
                                skip[m] = 1u;
                                folded = true;
                            } else if (is_fp && ins->width == 4u && k == 4) {
                                const char *mn = (ins->op == MI_T2_VLD) ? "vldmia" : "vstmia";
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                fprintf(out, "\t%s %s!, {s%u}\n", mn, gp_name(rn), t2_s_reg(vr));
                                skip[m] = 1u;
                                folded = true;
                            } else if (is_fp && ins->width == 8u && k == 8) {
                                const char *mn = (ins->op == MI_T2_VLD) ? "vldmia" : "vstmia";
                                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                                fprintf(out, "\t%s %s!, {d%u}\n", mn, gp_name(rn), t2_reg_num(vr));
                                skip[m] = 1u;
                                folded = true;
                            }
                            break;
                        }
                        if (arm_inst_stops_postinc_scan(cand, rn)) break;
                    }
                    if (folded) continue;
                }
            }

            /* Peephole B2: Fuse adjacent aligned 32-bit load/store pair into Thumb-2 LDRD / STRD! */
            if (elide_br_idx == UINT32_MAX && nxt < ninst &&
                (ins->op == MI_T2_LD || ins->op == MI_T2_ST)) {
                bool is_ld = false;
                MPReg rt = 0u, rt2 = 0u, rn = 0u;
                int64_t off = 0;
                if (t2_common_match_ldrd_strd(ins, &blk->insts.data[nxt],
                                              &is_ld, &rt, &rt2, &rn, &off)) {
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    if (off == 0) {
                        fprintf(out, "\t%s %s, %s, [%s]\n",
                                is_ld ? "ldrd" : "strd", gp_name(rt), gp_name(rt2), gp_name(rn));
                    } else {
                        fprintf(out, "\t%s %s, %s, [%s, #%" PRId64 "]\n",
                                is_ld ? "ldrd" : "strd", gp_name(rt), gp_name(rt2), gp_name(rn), off);
                    }
                    if (is_ld && (rt == T2_R12 || rt2 == T2_R12)) ctx->r12_valid = false;
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Peephole C2: Overflow ALU (aux_id==8) or CMP_SET/CMPI_SET whose boolean dst is only
             * consumed by BR_Z/BR_NZ (dead after branch) -> elide ite + mov #1/#0 + cmp #0! */
            if (elide_br_idx == UINT32_MAX && nxt < ninst &&
                (((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 8u && ins->op_count == 4u) ||
                 ins->op == MI_T2_CMP_SET || ins->op == MI_T2_CMPI_SET)) {
                bool is_ovf = (ins->op == MI_T2_ADD || ins->op == MI_T2_SUB);
                MPReg d_flag = is_ovf ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                MCond flag_cc = is_ovf ? t2_ovf_alu_cond(ins) : ins->ops[3].u.cond;
                uint32_t scan = nxt;
                uint32_t skipped_mid = 0u;
                bool br_match = false;
                MCond br_cc = MCOND_EQ;
                uint32_t t_raw = 0u;
                while (scan < ninst) {
                    if (skip[scan]) { scan++; continue; }
                    const MInst *br = &blk->insts.data[scan];
                    if ((br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ) &&
                        br->ops[0].u.preg == d_flag && br->ops[1].kind == MOP_BLOCK &&
                        d_flag < 16u &&
                        ((live_after[scan] & (UINT64_C(1) << d_flag)) == 0u || br->aux_id == 1u)) {
                        br_match = true;
                        br_cc    = (br->op == MI_T2_BR_NZ) ? flag_cc : pir_asm_invert_cond(flag_cc);
                        t_raw    = br->ops[1].u.block_id;
                        break;
                    }
                    if (skipped_mid >= 4u ||
                        t2_common_inst_touches_reg(br, d_flag) ||
                        !t2_inst_preserves_flags_and_reg(br, d_flag)) {
                        break;
                    }
                    skipped_mid++;
                    scan++;
                }
                if (br_match) {
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    if (is_ovf) {
                        t2_emit_ovf_alu(out, ins);
                        if (ins->ops[0].u.preg == T2_R12) ctx->r12_valid = false;
                    } else if (ins->op == MI_T2_CMP_SET) {
                        fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
                    } else {
                        emit_cmp_imm32(out, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
                        if (!t2_common_preserves_r12(ins)) ctx->r12_valid = false;
                    }
                    elide_br_idx = scan;
                    elide_br_cc  = br_cc;
                    elide_br_raw = t_raw;
                    continue;
                }
            }

            /* Peephole C: Flag-setting ADDI (adds/subs) + zero-equality branch (scanning across up to
             * 4 flag-preserving intervening instructions) -> elide cmp #0! */
            if (elide_br_idx == UINT32_MAX && ins->op == MI_T2_ADDI && ins->aux_id == 0u &&
                nxt < ninst && ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG) {
                MPReg dst = ins->ops[0].u.preg;
                MPReg src = ins->ops[1].u.preg;
                int32_t s32 = (int32_t)ins->ops[2].u.imm;
                if (t2_can_emit_adds_subs_imm32(dst, src, s32)) {
                    uint32_t scan = nxt;
                    uint32_t skipped_mid = 0u;
                    bool br_match = false;
                    MCond br_cc = MCOND_EQ;
                    uint32_t t_raw = 0u;
                    while (scan < ninst) {
                        if (skip[scan]) { scan++; continue; }
                        const MInst *br = &blk->insts.data[scan];
                        if ((br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ) &&
                            br->ops[0].u.preg == dst && br->ops[1].kind == MOP_BLOCK) {
                            br_match = true;
                            br_cc    = (br->op == MI_T2_BR_Z) ? MCOND_EQ : MCOND_NE;
                            t_raw    = br->ops[1].u.block_id;
                            break;
                        }
                        if (br->op == MI_T2_BCI && br->ops[0].u.preg == dst &&
                            br->ops[1].kind == MOP_IMM && br->ops[1].u.imm == 0 &&
                            (br->ops[2].u.cond == MCOND_EQ || br->ops[2].u.cond == MCOND_NE) &&
                            br->ops[3].kind == MOP_BLOCK) {
                            br_match = true;
                            br_cc    = br->ops[2].u.cond;
                            t_raw    = br->ops[3].u.block_id;
                            break;
                        }
                        if (skipped_mid >= 4u || !t2_inst_preserves_flags_and_reg(br, dst)) {
                            break;
                        }
                        skipped_mid++;
                        scan++;
                    }
                    if (br_match) {
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        t2_emit_adds_subs_imm32(out, dst, src, s32);
                        if (dst == T2_R12) ctx->r12_valid = false;
                        elide_br_idx = scan;
                        elide_br_cc  = br_cc;
                        elide_br_raw = t_raw;
                        continue;
                    }
                }
            }

            /* Adjacent MI_T2_CMP_SELECT fusion: elide redundant cmp/tst (and merge single-mov
             * pairs into a single ite/itt block when conditions match or are inverses)! */
            if (ins->op == MI_T2_CMP_SELECT && nxt < ninst &&
                t2_cmp_select_same_cmp(ins, &blk->insts.data[nxt])) {
                const MInst *ins1 = &blk->insts.data[nxt];
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                if (ins->aux_id2 == 1u) {
                    if (ins->ops[2].kind == MOP_IMM) {
                        emit_tst_imm32(ctx, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
                    } else {
                        MPReg lhs = ins->ops[1].u.preg, rhs = ins->ops[2].u.preg;
                        fprintf(out, "\t%s %s, %s\n", (t2_is_lo(lhs) && t2_is_lo(rhs)) ? "tst" : "tst.w",
                                gp_name(lhs), gp_name(rhs));
                    }
                } else if (ins->ops[2].kind == MOP_IMM) {
                    emit_cmp_imm32(out, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
                    if (!t2_common_preserves_r12(ins)) ctx->r12_valid = false;
                } else {
                    fprintf(out, "\tcmp %s, %s\n", gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
                }
                if (ins->ops[0].u.preg == T2_R12 || ins1->ops[0].u.preg == T2_R12) {
                    ctx->r12_valid = false;
                }
                MPReg dr0 = ins->ops[0].u.preg;
                MPReg dr1 = ins1->ops[0].u.preg;
                bool d0_is_t = (ins->ops[3].kind == MOP_PREG && ins->ops[3].u.preg == dr0);
                bool d0_is_f = (ins->ops[4].kind == MOP_PREG && ins->ops[4].u.preg == dr0);
                bool d1_is_t = (ins1->ops[3].kind == MOP_PREG && ins1->ops[3].u.preg == dr1);
                bool d1_is_f = (ins1->ops[4].kind == MOP_PREG && ins1->ops[4].u.preg == dr1);
                bool single0 = (d0_is_t || d0_is_f);
                bool single1 = (d1_is_t || d1_is_f);
                if (single0 && single1) {
                    MCond cc0 = (MCond)ins->aux_id;
                    MCond cc1 = (MCond)ins1->aux_id;
                    MCond c0  = d0_is_t ? pir_asm_invert_cond(cc0) : cc0;
                    const MOperand *s0 = d0_is_t ? &ins->ops[4] : &ins->ops[3];
                    MCond c1  = d1_is_t ? pir_asm_invert_cond(cc1) : cc1;
                    const MOperand *s1 = d1_is_t ? &ins1->ops[4] : &ins1->ops[3];
                    if (c1 == pir_asm_invert_cond(c0)) {
                        fprintf(out, "\tite %s\n", pir_asm_arm32_cond_str(c0));
                        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(c0), dr0, s0);
                        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(c1), dr1, s1);
                    } else if (c1 == c0) {
                        fprintf(out, "\titt %s\n", pir_asm_arm32_cond_str(c0));
                        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(c0), dr0, s0);
                        t2_emit_cond_mov_op(out, pir_asm_arm32_cond_str(c0), dr1, s1);
                    } else {
                        t2_emit_cmp_select_body(out, ins);
                        t2_emit_cmp_select_body(out, ins1);
                    }
                } else {
                    t2_emit_cmp_select_body(out, ins);
                    t2_emit_cmp_select_body(out, ins1);
                }
                skip[nxt] = 1u;
                const MInst *prev = ins1;
                uint32_t cur_k = nxt + 1u;
                while (cur_k < ninst && skip[cur_k]) cur_k++;
                while (cur_k < ninst && t2_cmp_select_same_cmp(prev, &blk->insts.data[cur_k])) {
                    t2_emit_cmp_select_body(out, &blk->insts.data[cur_k]);
                    if (blk->insts.data[cur_k].ops[0].u.preg == T2_R12) ctx->r12_valid = false;
                    skip[cur_k] = 1u;
                    prev = &blk->insts.data[cur_k];
                    cur_k++;
                    while (cur_k < ninst && skip[cur_k]) cur_k++;
                }
                continue;
            }

            /* Tail-call optimization: bl sym; [vpop;] pop {..., pc} / ret -> [vpop; pop {..., lr};] b.w sym */
            if (can_tail_call && ins->op == MI_T2_CALL && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_SYM && !ins->ops[0].u.sym.is_tls && nxt < ninst) {
                uint32_t after_nxt = nxt + 1u;
                while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
                const MInst *n1 = &blk->insts.data[nxt];
                if (elide_tail_frame && after_nxt == ninst && n1->op == MI_T2_POP &&
                    (uint32_t)n1->ops[0].u.imm == tail_ret_mask) {
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    fputs("\tb.w ", out);
                    pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
                    fputc('\n', out);
                    skip[nxt] = 1u;
                    continue;
                }
                if (after_nxt == ninst && n1->op == MI_T2_RET) {
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                    fputs("\tb.w ", out);
                    pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
                    fputc('\n', out);
                    skip[nxt] = 1u;
                    continue;
                }
                if (after_nxt == ninst && n1->op == MI_T2_POP) {
                    uint32_t pm = (uint32_t)n1->ops[0].u.imm;
                    if ((pm & (1u << 15u)) != 0u && (pm & 0x100Fu) == 0u) {
                        MInst pop_lr = *n1;
                        pop_lr.ops[0].u.imm = (int64_t)((pm & ~(1u << 15u)) | (1u << 14u));
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        emit_inst(ctx, mf, &pop_lr);
                        fputs("\tb.w ", out);
                        pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
                        fputc('\n', out);
                        skip[nxt] = 1u;
                        continue;
                    }
                }
                if (n1->op == MI_T2_VPOP && after_nxt < ninst &&
                    blk->insts.data[after_nxt].op == MI_T2_POP) {
                    uint32_t after2 = after_nxt + 1u;
                    while (after2 < ninst && skip[after2]) after2++;
                    uint32_t pm = (uint32_t)blk->insts.data[after_nxt].ops[0].u.imm;
                    if (after2 == ninst && (pm & (1u << 15u)) != 0u && (pm & 0x100Fu) == 0u) {
                        MInst pop_lr = blk->insts.data[after_nxt];
                        pop_lr.ops[0].u.imm = (int64_t)((pm & ~(1u << 15u)) | (1u << 14u));
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                        emit_inst(ctx, mf, n1);
                        emit_inst(ctx, mf, &pop_lr);
                        fputs("\tb.w ", out);
                        pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_arm32_needs_sym_quote);
                        fputc('\n', out);
                        skip[nxt] = 1u;
                        skip[after_nxt] = 1u;
                        continue;
                    }
                }
            }
            if (elide_tail_frame && ins->op == MI_T2_POP &&
                (uint32_t)ins->ops[0].u.imm == tail_ret_mask) {
                pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
                fprintf(out, "\tbx lr\n");
                continue;
            }

            /* Phi-copy back-edge trampoline elimination (1..4 flag-preserving mov/vmov copies). */
            if (t2_try_emit_phi_backedge(ctx, mod, mf, blk, b, next_live, live_in,
                                         j, nxt, skip, &loc_st, false, MCOND_EQ, 0u)) {
                continue;
            }

            /* CFG IT-block if-conversion for forward triangles (1..4 insns) & tiny diamonds. */
            if (t2_try_emit_it_cfg(ctx, mod, mf, pred_cnt, b, next_live,
                                   j, nxt, skip, &loc_st, false, MCOND_EQ, 0u)) {
                continue;
            }

            /* Invert conditional branch followed by trailing MI_T2_B:
             *   Case 1 (target == next_live): invert to b<!cc> alt and drop MI_T2_B.
             *   Case 2 (target forward && alt backward): invert to b<!cc> alt; b target
             *          so hot loop backedges take 1 branch/iter instead of 2! */
            uint8_t tgt_idx = 0u;
            uint32_t after_nxt = (nxt < ninst) ? (nxt + 1u) : ninst;
            while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
            if (nxt < ninst && after_nxt == ninst &&
                blk->insts.data[nxt].op == MI_T2_B &&
                blk->insts.data[nxt].op_count >= 1u &&
                blk->insts.data[nxt].ops[0].kind == MOP_BLOCK &&
                arm_is_cond_br(ins->op, &tgt_idx) &&
                ins->op_count > tgt_idx &&
                ins->ops[tgt_idx].kind == MOP_BLOCK) {
                uint32_t t_raw = ins->ops[tgt_idx].u.block_id;
                uint32_t t_blk = redir_blk(ctx, t_raw);
                uint32_t alt_bid = blk->insts.data[nxt].ops[0].u.block_id;
                uint32_t f_blk = redir_blk(ctx, alt_bid);
                if (t_blk == next_live) {
                    if (f_blk != next_live) {
                        MInst inv = *ins;
                        if (inv.op == MI_T2_BR_NZ)      inv.op = MI_T2_BR_Z;
                        else if (inv.op == MI_T2_BR_Z)  inv.op = MI_T2_BR_NZ;
                        else                            inv.ops[2].u.cond = pir_asm_invert_cond(inv.ops[2].u.cond);
                        inv.ops[tgt_idx].u.block_id = alt_bid;
                        pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, inv.loc_idx);
                        emit_inst(ctx, mf, &inv);
                    }
                    skip[nxt] = 1u;
                    continue;
                }
                if (t_blk > b && f_blk <= b && ins->op != MI_T2_FBC) {
                    MInst inv = *ins;
                    if (inv.op == MI_T2_BR_NZ)      inv.op = MI_T2_BR_Z;
                    else if (inv.op == MI_T2_BR_Z)  inv.op = MI_T2_BR_NZ;
                    else                            inv.ops[2].u.cond = pir_asm_invert_cond(inv.ops[2].u.cond);
                    inv.ops[tgt_idx].u.block_id = alt_bid;
                    pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, inv.loc_idx);
                    emit_inst(ctx, mf, &inv);
                    fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, t_blk);
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Elide trailing fallthrough unconditional branch to next_live. */
            if (ins->op == MI_T2_B && nxt == ninst &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK &&
                redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }

            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            bool keep_r12 = t2_common_preserves_r12(ins);
            bool def_r12  = (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG &&
                             ins->ops[0].is_def && ins->ops[0].u.preg == T2_R12);
            emit_inst(ctx, mf, ins);
            if (def_r12 && ins->op != MI_T2_LI) {
                ctx->r12_valid = false;
            } else if (!keep_r12 && ins->op != MI_T2_LI && ins->op != MI_T2_LOAD_IMM_FP &&
                       ins->op != MI_T2_ANDI && ins->op != MI_T2_ORI && ins->op != MI_T2_XORI) {
                ctx->r12_valid = false;
            }
        }

        if (skip != skip_buf) free(skip);
        if (live_after != live_after_buf) free(live_after);
    }

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_arm32_needs_sym_quote);

    ctx->blk_redir = NULL;
    ctx->blk_skip  = NULL;
    free(pred_cnt);
    free(live_in);
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_thumb2_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    T2AsmCtx *ctx = (T2AsmCtx *)calloc(1u, sizeof(T2AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_arm32_needs_sym_quote, t2_emit_function);
    if (pir_arm_effective_isa(target) == PIR_ARM_ISA_V8M_MAIN) {
        ctx->base.header_prefix = target->caps.has_hw_fp
            ? "@ Generated by pirc (ARM Thumb-2 ARMv8-M Mainline FPv5-D16)\n\t.syntax unified\n\t.arch armv8-m.main\n\t.fpu fpv5-d16\n\t.thumb\n"
            : "@ Generated by pirc (ARM Thumb-2 ARMv8-M Mainline soft-float)\n\t.syntax unified\n\t.arch armv8-m.main\n\t.thumb\n";
    } else {
        ctx->base.header_prefix = target->caps.has_hw_fp
            ? "@ Generated by pirc (ARM Thumb-2 ARMv7E-M FPv5-D16)\n\t.syntax unified\n\t.arch armv7e-m\n\t.fpu fpv5-d16\n\t.thumb\n"
            : "@ Generated by pirc (ARM Thumb-2 ARMv7-M soft-float)\n\t.syntax unified\n\t.arch armv7-m\n\t.thumb\n";
    }
}
