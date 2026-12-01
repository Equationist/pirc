/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 GNU Assembly Emitter.
 *
 * Emits standard GAS Motorola syntax targeting MC68040 (hardware 32x32->64 muls.l/mulu.l,
 * 32/32->32 divs.l/divu.l, cas.{b,w,l} atomics, IEEE-754 single/double FPU %fp0..%fp7).
 *
 * Register discipline in assembly lowering:
 *   - %d0..%d7 hold GP values (regalloc pool d0..d4, scratches d5..d7).
 *   - %a0, %a1 are caller-saved address temporaries NEVER allocated by regalloc, so address
 *     computation and base/displacement materialization NEVER clobber any data register.
 *   - %a6 is the frame pointer; %a7 (%sp) is the stack pointer.
 *   - %fp0..%fp7 hold IEEE-754 floating-point values (pool fp0..fp4, scratches fp5..fp7).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *m68k_reg_name(MPReg r) {
    static const char *const D_NAMES[8] = {
        "%d0", "%d1", "%d2", "%d3", "%d4", "%d5", "%d6", "%d7"
    };
    static const char *const A_NAMES[8] = {
        "%a0", "%a1", "%a2", "%a3", "%a4", "%a5", "%a6", "%sp"
    };
    static const char *const FP_NAMES[8] = {
        "%fp0", "%fp1", "%fp2", "%fp3", "%fp4", "%fp5", "%fp6", "%fp7"
    };
    if (r < 8u) return D_NAMES[r];
    if (r < 16u) return A_NAMES[r - 8u];
    if (r >= 32u && r < 40u) return FP_NAMES[r - 32u];
    return "%d0";
}

static bool m68k_is_a_reg(MPReg r) {
    return r >= 8u && r < 16u;
}

static const char *m68k_cond_cc(MCond cc) {
    static const char *const CC[16] = {
        [MCOND_EQ] = "eq", [MCOND_NE] = "ne", [MCOND_LT] = "lt", [MCOND_LE] = "le",
        [MCOND_GT] = "gt", [MCOND_GE] = "ge", [MCOND_CC] = "cs", [MCOND_LS] = "ls",
        [MCOND_HI] = "hi", [MCOND_CS] = "cc", [MCOND_MI] = "mi", [MCOND_PL] = "pl",
        [MCOND_VS] = "vs", [MCOND_VC] = "vc", [MCOND_P]  = "t",  [MCOND_NP] = "f"
    };
    return ((unsigned)cc < 16u) ? CC[(unsigned)cc] : "eq";
}

static const char *m68k_size_sfx(uint8_t w) {
    if (w == 1u) return "b";
    if (w == 2u) return "w";
    return "l";
}

static inline uint32_t m68k_pool_add(PirConstPool *pool, uint8_t width, uint64_t bits) {
    return pir_const_pool_add(pool, bits, width);
}

static void emit_movem_reglist(FILE *out, uint32_t mask, bool is_fp) {
    bool first = true;
    for (uint32_t r = 0u; r < 8u; ++r) {
        if ((mask & (1u << r)) == 0u) continue;
        if (!first) fputc('/', out);
        first = false;
        if (is_fp) fprintf(out, "%%fp%u", r);
        else fprintf(out, "%%d%u", r);
    }
}

typedef struct {
    PirAsmBaseCtx   base;
    PirConstPool    pool;
    const uint32_t *blk_redir;
    uint32_t        lbl_seq;
} M68kAsmCtx;

static inline uint32_t m68k_redir(const M68kAsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static bool m68k_is_fp_preg(MPReg r) {
    return r >= 32u && r < 40u;
}

/* Format effective address for (base + disp):
 *   - Direct (%aN) / d16(%aN) when base is an A-reg (%a6/%sp) and disp fits in int16.
 *   - movea.l base, %a0 + (%a0) / d16(%a0) when base is a D-reg and disp fits in int16.
 *   - Fallback to movea.l + adda.l #disp, %a0 + (%a0) when disp is outside int16. */
static void emit_mem_ea(FILE *out, MPReg base, int64_t disp, char *ea, size_t ea_sz) {
    if (m68k_is_a_reg(base)) {
        if (disp == 0) {
            snprintf(ea, ea_sz, "(%s)", m68k_reg_name(base));
        } else if (disp >= -32768 && disp <= 32767) {
            snprintf(ea, ea_sz, "%" PRId64 "(%s)", disp, m68k_reg_name(base));
        } else {
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(base));
            fprintf(out, "    adda.l #%" PRId64 ", %%a0\n", disp);
            snprintf(ea, ea_sz, "(%%a0)");
        }
    } else {
        fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(base));
        if (disp == 0) {
            snprintf(ea, ea_sz, "(%%a0)");
        } else if (disp >= -32768 && disp <= 32767) {
            snprintf(ea, ea_sz, "%" PRId64 "(%%a0)", disp);
        } else {
            fprintf(out, "    adda.l #%" PRId64 ", %%a0\n", disp);
            snprintf(ea, ea_sz, "(%%a0)");
        }
    }
}

static MPReg pick_tmp_d(MPReg avoid1, MPReg avoid2, MPReg avoid3) {
    for (uint32_t r = 0u; r < 8u; ++r) {
        MPReg cand = M68K_D(r);
        if (cand != avoid1 && cand != avoid2 && cand != avoid3) return cand;
    }
    return M68K_D0;
}

/* Emit a 2-address GP binary op (dst = lhs OP rhs) safely for all reg aliases.
 * allows_a0_src: true for add.l/sub.l (which accept %a0 as src), false for and.l/or.l/eor.l/muls.l. */
static void emit_gp_binop(FILE *out, const char *mnem, MPReg dst, MPReg lhs, MPReg rhs,
                          bool allows_a0_src, bool is_comm) {
    const char *dn = m68k_reg_name(dst);
    const char *ln = m68k_reg_name(lhs);
    const char *rn = m68k_reg_name(rhs);
    if (dst == lhs) {
        fprintf(out, "    %s %s, %s\n", mnem, rn, dn);
    } else if (is_comm && dst == rhs) {
        fprintf(out, "    %s %s, %s\n", mnem, ln, dn);
    } else if (dst != rhs) {
        fprintf(out, "    move.l %s, %s\n", ln, dn);
        fprintf(out, "    %s %s, %s\n", mnem, rn, dn);
    } else if (allows_a0_src) {
        fprintf(out, "    movea.l %s, %%a0\n", rn);
        fprintf(out, "    move.l %s, %s\n", ln, dn);
        fprintf(out, "    %s %%a0, %s\n", mnem, dn);
    } else {
        /* dst == rhs && dst != lhs && !is_comm && !allows_a0_src */
        fprintf(out, "    move.l %s, -(%%sp)\n", rn);
        fprintf(out, "    move.l %s, %s\n", ln, dn);
        if (strcmp(mnem, "eor.l") == 0) {
            /* eor.l only allows Dn as source! Pick a temp D reg distinct from dst and lhs. */
            MPReg tmp = pick_tmp_d(dst, lhs, MREG_NONE);
            const char *tn = m68k_reg_name(tmp);
            fprintf(out, "    move.l %s, %%a0\n", tn);
            fprintf(out, "    move.l (%%sp)+, %s\n", tn);
            fprintf(out, "    eor.l %s, %s\n", tn, dn);
            fprintf(out, "    move.l %%a0, %s\n", tn);
        } else {
            fprintf(out, "    %s (%%sp)+, %s\n", mnem, dn);
        }
    }
}

/* Emit a 2-address FP binary op (dst = lhs OP rhs) safely for all reg aliases. */
static void emit_fp_binop(FILE *out, const char *mnem, MPReg dst, MPReg lhs, MPReg rhs, bool is_comm) {
    const char *dn = m68k_reg_name(dst);
    const char *ln = m68k_reg_name(lhs);
    const char *rn = m68k_reg_name(rhs);
    if (dst == lhs) {
        fprintf(out, "    %s.x %s, %s\n", mnem, rn, dn);
    } else if (is_comm && dst == rhs) {
        fprintf(out, "    %s.x %s, %s\n", mnem, ln, dn);
    } else if (dst != rhs) {
        fprintf(out, "    fmove.x %s, %s\n", ln, dn);
        fprintf(out, "    %s.x %s, %s\n", mnem, rn, dn);
    } else {
        fprintf(out, "    fmove.x %s, -(%%sp)\n", rn);
        fprintf(out, "    fmove.x %s, %s\n", ln, dn);
        fprintf(out, "    %s.x (%%sp)+, %s\n", mnem, dn);
    }
}

static void emit_shift_imm(FILE *out, const char *mnem, MPReg dst, MPReg src, uint32_t sh) {
    if (dst != src) {
        fprintf(out, "    move.l %s, %s\n", m68k_reg_name(src), m68k_reg_name(dst));
    }
    while (sh > 0u) {
        uint32_t step = sh > 8u ? 8u : sh;
        fprintf(out, "    %s.l #%u, %s\n", mnem, step, m68k_reg_name(dst));
        sh -= step;
    }
}

static void emit_shift_reg(FILE *out, const char *mnem, MPReg dst, MPReg lhs, MPReg cnt) {
    if (dst == lhs) {
        fprintf(out, "    %s.l %s, %s\n", mnem, m68k_reg_name(cnt), m68k_reg_name(dst));
    } else if (dst != cnt) {
        fprintf(out, "    move.l %s, %s\n", m68k_reg_name(lhs), m68k_reg_name(dst));
        fprintf(out, "    %s.l %s, %s\n", mnem, m68k_reg_name(cnt), m68k_reg_name(dst));
    } else {
        /* dst == cnt && dst != lhs: pick tmp distinct from BOTH dst (cnt) and lhs! */
        MPReg tmp = pick_tmp_d(dst, lhs, MREG_NONE);
        const char *tn = m68k_reg_name(tmp);
        fprintf(out, "    move.l %s, %%a0\n", tn);
        fprintf(out, "    move.l %s, %s\n", m68k_reg_name(cnt), tn);
        fprintf(out, "    move.l %s, %s\n", m68k_reg_name(lhs), m68k_reg_name(dst));
        fprintf(out, "    %s.l %s, %s\n", mnem, tn, m68k_reg_name(dst));
        fprintf(out, "    move.l %%a0, %s\n", tn);
    }
}

static void emit_inst_m68k(M68kAsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->base.out;
    uint32_t func_id = mf->fn_index;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    PirConstPool *pool = &ctx->pool;
    uint32_t *lbl_seq = &ctx->lbl_seq;
    switch ((int)ins->op) {
        case MI_T2_LI: {
            MPReg d = ins->ops[0].u.preg;
            int64_t v = (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm;
            if (!m68k_is_a_reg(d) && v >= -128 && v <= 127) {
                fprintf(out, "    moveq #%" PRId64 ", %s\n", v, m68k_reg_name(d));
            } else {
                fprintf(out, "    move.l #%" PRId64 ", %s\n", v, m68k_reg_name(d));
            }
            break;
        }

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) {
                if (m68k_is_a_reg(d)) {
                    fprintf(out, "    movea.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
                } else {
                    fprintf(out, "    move.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
                }
            }
            break;
        }

        case MI_T2_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) {
                fprintf(out, "    move.l #%s, %s\n", sym, m68k_reg_name(d));
            } else if (off > 0) {
                fprintf(out, "    move.l #%s+%" PRId64 ", %s\n", sym, off, m68k_reg_name(d));
            } else {
                fprintf(out, "    move.l #%s%" PRId64 ", %s\n", sym, off, m68k_reg_name(d));
            }
            break;
        }

        case MI_T2_LD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *dn = m68k_reg_name(d);
            char ea[48];
            emit_mem_ea(out, base, disp, ea, sizeof(ea));
            if (ins->width == 1u) {
                if (!ins->is_signed) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.b %s, %s\n", ea, dn);
                if (ins->is_signed) fprintf(out, "    extb.l %s\n", dn);
            } else if (ins->width == 2u) {
                if (!ins->is_signed) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.w %s, %s\n", ea, dn);
                if (ins->is_signed) fprintf(out, "    ext.l %s\n", dn);
            } else {
                fprintf(out, "    move.l %s, %s\n", ea, dn);
            }
            break;
        }

        case MI_T2_ST: {
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *sfx = m68k_size_sfx(ins->width);
            char ea[48];
            emit_mem_ea(out, base, disp, ea, sizeof(ea));
            if (ins->ops[0].kind == MOP_IMM) {
                int64_t v = (ins->width == 1u) ? (int64_t)(uint8_t)ins->ops[0].u.imm
                          : (ins->width == 2u) ? (int64_t)(uint16_t)ins->ops[0].u.imm
                                               : (int64_t)(int32_t)(uint32_t)ins->ops[0].u.imm;
                fprintf(out, "    move.%s #%" PRId64 ", %s\n", sfx, v, ea);
            } else {
                fprintf(out, "    move.%s %s, %s\n", sfx, m68k_reg_name(ins->ops[0].u.preg), ea);
            }
            break;
        }

        case MI_T2_LD_IDX: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            MPReg idx  = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm & 3u;
            uint32_t sc = 1u << sh;
            const char *in = m68k_reg_name(idx);
            const char *dn = m68k_reg_name(d);
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(base));
            if (m68k_is_fp_preg(d)) {
                const char *sfx = (ins->width == 8u) ? "d" : "s";
                fprintf(out, "    fmove.%s 0(%%a0,%s.l*%u), %s\n", sfx, in, sc, dn);
            } else if (ins->width == 1u) {
                if (!ins->is_signed && d != idx) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.b 0(%%a0,%s.l*%u), %s\n", in, sc, dn);
                if (ins->is_signed) fprintf(out, "    extb.l %s\n", dn);
                else if (d == idx)  fprintf(out, "    and.l #255, %s\n", dn);
            } else if (ins->width == 2u) {
                if (!ins->is_signed && d != idx) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.w 0(%%a0,%s.l*%u), %s\n", in, sc, dn);
                if (ins->is_signed) fprintf(out, "    ext.l %s\n", dn);
                else if (d == idx)  fprintf(out, "    and.l #65535, %s\n", dn);
            } else {
                fprintf(out, "    move.l 0(%%a0,%s.l*%u), %s\n", in, sc, dn);
            }
            break;
        }

        case MI_T2_ST_IDX: {
            MPReg base = ins->ops[1].u.preg;
            MPReg idx  = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm & 3u;
            uint32_t sc = 1u << sh;
            const char *in = m68k_reg_name(idx);
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(base));
            if (ins->ops[0].kind == MOP_IMM) {
                const char *sfx = m68k_size_sfx(ins->width);
                int64_t v = (ins->width == 1u) ? (int64_t)(uint8_t)ins->ops[0].u.imm
                          : (ins->width == 2u) ? (int64_t)(uint16_t)ins->ops[0].u.imm
                                               : (int64_t)(int32_t)(uint32_t)ins->ops[0].u.imm;
                fprintf(out, "    move.%s #%" PRId64 ", 0(%%a0,%s.l*%u)\n", sfx, v, in, sc);
            } else {
                MPReg s = ins->ops[0].u.preg;
                if (m68k_is_fp_preg(s)) {
                    const char *sfx = (ins->width == 8u) ? "d" : "s";
                    fprintf(out, "    fmove.%s %s, 0(%%a0,%s.l*%u)\n", sfx, m68k_reg_name(s), in, sc);
                } else {
                    const char *sfx = m68k_size_sfx(ins->width);
                    fprintf(out, "    move.%s %s, 0(%%a0,%s.l*%u)\n", sfx, m68k_reg_name(s), in, sc);
                }
            }
            break;
        }

        case MI_T2_VLD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *sfx = (ins->width == 8u) ? "d" : "s";
            char ea[48];
            emit_mem_ea(out, base, disp, ea, sizeof(ea));
            fprintf(out, "    fmove.%s %s, %s\n", sfx, ea, m68k_reg_name(d));
            break;
        }

        case MI_T2_VST: {
            MPReg s = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *sfx = (ins->width == 8u) ? "d" : "s";
            char ea[48];
            emit_mem_ea(out, base, disp, ea, sizeof(ea));
            fprintf(out, "    fmove.%s %s, %s\n", sfx, m68k_reg_name(s), ea);
            break;
        }

        case MI_T2_PUSH: {
            if (ins->aux_id == 1u) {
                fprintf(out, "    link.w %%a6, #%" PRId64 "\n", ins->ops[0].u.imm);
            } else {
                uint32_t mask = (uint32_t)ins->ops[0].u.imm;
                if (mask != 0u) {
                    fprintf(out, "    movem.l ");
                    emit_movem_reglist(out, mask, false);
                    fprintf(out, ", -(%%sp)\n");
                }
            }
            break;
        }

        case MI_T2_POP: {
            if (ins->aux_id == 1u) {
                fprintf(out, "    unlk %%a6\n");
            } else {
                uint32_t mask = (uint32_t)ins->ops[0].u.imm;
                if (mask != 0u) {
                    fprintf(out, "    movem.l (%%sp)+, ");
                    emit_movem_reglist(out, mask, false);
                    fprintf(out, "\n");
                }
            }
            break;
        }

        case MI_T2_VPUSH: {
            uint32_t mask = (uint32_t)ins->ops[0].u.imm;
            if (mask != 0u) {
                fprintf(out, "    fmovem.x ");
                emit_movem_reglist(out, mask, true);
                fprintf(out, ", -(%%sp)\n");
            }
            break;
        }

        case MI_T2_VPOP: {
            uint32_t mask = (uint32_t)ins->ops[0].u.imm;
            if (mask != 0u) {
                fprintf(out, "    fmovem.x (%%sp)+, ");
                emit_movem_reglist(out, mask, true);
                fprintf(out, "\n");
            }
            break;
        }

        case MI_T2_ADJ_SP: {
            int64_t delta = ins->ops[0].u.imm;
            if (delta != 0) {
                if (delta >= -32768 && delta <= 32767) {
                    fprintf(out, "    lea %" PRId64 "(%%sp), %%sp\n", delta);
                } else {
                    fprintf(out, "    adda.l #%" PRId64 ", %%sp\n", delta);
                }
            }
            break;
        }

        case MI_VA_START: {
            MPReg ap = ins->ops[0].u.preg;
            int64_t va_off = ins->ops[1].u.imm;
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(ap));
            if (va_off >= -32768 && va_off <= 32767) {
                fprintf(out, "    lea %" PRId64 "(%%a6), %%a1\n", va_off);
            } else {
                fprintf(out, "    movea.l %%a6, %%a1\n");
                fprintf(out, "    adda.l #%" PRId64 ", %%a1\n", va_off);
            }
            fprintf(out, "    move.l %%a1, (%%a0)\n");
            break;
        }

        case MI_T2_ADD:
            emit_gp_binop(out, "add.l", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true, true);
            break;

        case MI_T2_ADDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (m68k_is_a_reg(d) && m68k_is_a_reg(s)) {
                if (imm == 0) {
                    if (d != s) fprintf(out, "    movea.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
                } else if (imm >= -32768 && imm <= 32767) {
                    fprintf(out, "    lea %" PRId64 "(%s), %s\n", imm, m68k_reg_name(s), m68k_reg_name(d));
                } else {
                    if (d != s) fprintf(out, "    movea.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
                    fprintf(out, "    adda.l #%" PRId64 ", %s\n", imm, m68k_reg_name(d));
                }
            } else if (!m68k_is_a_reg(d) && m68k_is_a_reg(s) && imm != 0 && imm >= -32768 && imm <= 32767) {
                fprintf(out, "    lea %" PRId64 "(%s), %%a0\n", imm, m68k_reg_name(s));
                fprintf(out, "    move.l %%a0, %s\n", m68k_reg_name(d));
            } else {
                if (d != s) {
                    if (m68k_is_a_reg(d)) fprintf(out, "    movea.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
                    else fprintf(out, "    move.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
                }
                if (imm != 0) {
                    if (m68k_is_a_reg(d)) fprintf(out, "    adda.l #%" PRId64 ", %s\n", imm, m68k_reg_name(d));
                    else fprintf(out, "    add.l #%" PRId64 ", %s\n", imm, m68k_reg_name(d));
                }
            }
            break;
        }

        case MI_T2_SUB:
            emit_gp_binop(out, "sub.l", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true, false);
            break;

        case MI_T2_MUL:
            emit_gp_binop(out, "muls.l", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            break;

        case MI_T2_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg;
            MPReg dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg;
            MPReg rhs = ins->ops[3].u.preg;
            const char *op = ins->is_signed ? "muls.l" : "mulu.l";
            fprintf(out, "    move.l %s, -(%%sp)\n", m68k_reg_name(rhs));
            if (dlo != lhs) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(lhs), m68k_reg_name(dlo));
            fprintf(out, "    %s (%%sp)+, %s:%s\n", op, m68k_reg_name(dhi), m68k_reg_name(dlo));
            break;
        }

        case MI_T2_DIV: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MPReg rhs = ins->ops[2].u.preg;
            const char *op = ins->is_signed ? "divs.l" : "divu.l";
            if (d == rhs && d != lhs) {
                fprintf(out, "    move.l %s, -(%%sp)\n", m68k_reg_name(rhs));
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(lhs), m68k_reg_name(d));
                fprintf(out, "    %s (%%sp)+, %s\n", op, m68k_reg_name(d));
            } else {
                if (d != lhs) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(lhs), m68k_reg_name(d));
                fprintf(out, "    %s %s, %s\n", op, m68k_reg_name(rhs), m68k_reg_name(d));
            }
            break;
        }

        case MI_T2_AND:
            emit_gp_binop(out, "and.l", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            break;

        case MI_T2_ANDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (d != s) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
            fprintf(out, "    and.l #%" PRId64 ", %s\n", imm, m68k_reg_name(d));
            break;
        }

        case MI_T2_OR:
            emit_gp_binop(out, "or.l", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            break;

        case MI_T2_ORI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (d != s) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
            fprintf(out, "    or.l #%" PRId64 ", %s\n", imm, m68k_reg_name(d));
            break;
        }

        case MI_T2_XOR:
            emit_gp_binop(out, "eor.l", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false, true);
            break;

        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (d != s) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
            fprintf(out, "    eor.l #%" PRId64 ", %s\n", imm, m68k_reg_name(d));
            break;
        }

        case MI_T2_SHLI:
            emit_shift_imm(out, "lsl", ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            break;

        case MI_T2_LSRI:
            emit_shift_imm(out, "lsr", ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            break;

        case MI_T2_ASRI:
            emit_shift_imm(out, "asr", ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            break;

        case MI_T2_SHL:
            emit_shift_reg(out, "lsl", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            break;

        case MI_T2_LSR:
            emit_shift_reg(out, "lsr", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            break;

        case MI_T2_ASR:
            emit_shift_reg(out, "asr", ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            break;

        case MI_T2_EXT: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            const char *dn = m68k_reg_name(d);
            if (d != s) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(s), dn);
            if (ins->width == 1u) {
                if (ins->is_signed) fprintf(out, "    extb.l %s\n", dn);
                else                fprintf(out, "    and.l #255, %s\n", dn);
            } else if (ins->width == 2u) {
                if (ins->is_signed) fprintf(out, "    ext.l %s\n", dn);
                else                fprintf(out, "    and.l #65535, %s\n", dn);
            }
            break;
        }

        case MI_T2_CMP_SET: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg lhs = ins->ops[1].u.preg;
            MPReg rhs = ins->ops[2].u.preg;
            MCond cc  = ins->ops[3].u.cond;
            fprintf(out, "    cmp.l %s, %s\n", m68k_reg_name(rhs), m68k_reg_name(lhs));
            fprintf(out, "    s%s %s\n", m68k_cond_cc(cc), m68k_reg_name(d));
            fprintf(out, "    and.l #1, %s\n", m68k_reg_name(d));
            break;
        }

        case MI_T2_CMPI_SET: {
            MPReg d     = ins->ops[0].u.preg;
            MPReg lhs   = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            MCond cc    = ins->ops[3].u.cond;
            if (imm == 0) {
                fprintf(out, "    tst.l %s\n", m68k_reg_name(lhs));
            } else {
                fprintf(out, "    cmp.l #%" PRId64 ", %s\n", imm, m68k_reg_name(lhs));
            }
            fprintf(out, "    s%s %s\n", m68k_cond_cc(cc), m68k_reg_name(d));
            fprintf(out, "    and.l #1, %s\n", m68k_reg_name(d));
            break;
        }

        case MI_T2_SELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            uint32_t l_false = (*lbl_seq)++;
            uint32_t l_done  = (*lbl_seq)++;
            fprintf(out, "    tst.l %s\n", m68k_reg_name(cond));
            fprintf(out, "    beq .L%u_s%u\n", func_id, l_false);
            if (d != tv) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(tv), m68k_reg_name(d));
            fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
            fprintf(out, ".L%u_s%u:\n", func_id, l_false);
            if (d != fv) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(fv), m68k_reg_name(d));
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FSELECT: {
            MPReg d    = ins->ops[0].u.preg;
            MPReg cond = ins->ops[1].u.preg;
            MPReg tv   = ins->ops[2].u.preg;
            MPReg fv   = ins->ops[3].u.preg;
            uint32_t l_false = (*lbl_seq)++;
            uint32_t l_done  = (*lbl_seq)++;
            fprintf(out, "    tst.l %s\n", m68k_reg_name(cond));
            fprintf(out, "    beq .L%u_s%u\n", func_id, l_false);
            if (d != tv) fprintf(out, "    fmove.x %s, %s\n", m68k_reg_name(tv), m68k_reg_name(d));
            fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
            fprintf(out, ".L%u_s%u:\n", func_id, l_false);
            if (d != fv) fprintf(out, "    fmove.x %s, %s\n", m68k_reg_name(fv), m68k_reg_name(d));
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "    fmove.x %s, %s\n", m68k_reg_name(s), m68k_reg_name(d));
            break;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint8_t w = (ins->width == 8u) ? 8u : 4u;
            uint64_t mask_bits = (w == 4u) ? (bits & UINT64_C(0xFFFFFFFF)) : bits;
            if (mask_bits == 0u) {
                fprintf(out, "    fmove.l #0, %s\n", m68k_reg_name(d));
                break;
            }
            uint32_t cid = m68k_pool_add(pool, w, bits);
            fprintf(out, "    lea .Lfc_%u_%u, %%a0\n", func_id, cid);
            fprintf(out, "    fmove.%s (%%a0), %s\n", (w == 8u) ? "d" : "s", m68k_reg_name(d));
            break;
        }

        case MI_T2_VMOV_G2S: {
            fprintf(out, "    fmove.s %s, %s\n", m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_VMOV_S2G: {
            fprintf(out, "    fmove.s %s, %s\n", m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            break;
        }

        case MI_T2_FADD:
            emit_fp_binop(out, (ins->width == 8u) ? "fdadd" : "fsadd",
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true);
            break;

        case MI_T2_FSUB:
            emit_fp_binop(out, (ins->width == 8u) ? "fdsub" : "fssub",
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false);
            break;

        case MI_T2_FMUL:
            emit_fp_binop(out, (ins->width == 8u) ? "fdmul" : "fsmul",
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, true);
            break;

        case MI_T2_FDIV:
            emit_fp_binop(out, (ins->width == 8u) ? "fddiv" : "fsdiv",
                          ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, false);
            break;

        case MI_T2_FNEG:
            fprintf(out, "    fneg.x %s, %s\n", m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FABS:
            fprintf(out, "    fabs.x %s, %s\n", m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FSQRT:
            fprintf(out, "    %s.x %s, %s\n", (ins->width == 8u) ? "fdsqrt" : "fssqrt",
                    m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FCVT_F2F:
            fprintf(out, "    %s.x %s, %s\n", (ins->width == 8u) ? "fdmove" : "fsmove",
                    m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_FCVT_I2F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            const char *dn = m68k_reg_name(d);
            const char *sn = m68k_reg_name(s);
            const char *rnd = (ins->width == 8u) ? "fdmove" : "fsmove";
            if (ins->is_signed) {
                fprintf(out, "    %s.l %s, %s\n", rnd, sn, dn);
            } else {
                uint32_t l_pos = (*lbl_seq)++;
                uint32_t cid_2p32 = m68k_pool_add(pool, 8u, UINT64_C(0x41F0000000000000)); /* 2^32 */
                fprintf(out, "    fmove.l %s, %s\n", sn, dn);
                fprintf(out, "    tst.l %s\n", sn);
                fprintf(out, "    bpl .L%u_s%u\n", func_id, l_pos);
                fprintf(out, "    lea .Lfc_%u_%u, %%a0\n", func_id, cid_2p32);
                fprintf(out, "    fadd.d (%%a0), %s\n", dn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_pos);
                fprintf(out, "    %s.x %s, %s\n", rnd, dn, dn);
            }
            break;
        }

        case MI_T2_FCVT_F2I: {
            MPReg d   = ins->ops[0].u.preg;
            MPReg s   = ins->ops[1].u.preg;
            MPReg tmp = (s == M68K_FP(7u)) ? M68K_FP(6u) : M68K_FP(7u);
            const char *dn = m68k_reg_name(d);
            const char *sn = m68k_reg_name(s);
            const char *tn = m68k_reg_name(tmp);
            uint8_t iw = ins->aux_width ? ins->aux_width : 4u;
            uint32_t mode = ins->aux_id; /* 0=undef/wrap, 1=sat, 2=trap */

            /* Compute min/max_excl bounds in f64 for [sat]/[trap]. */
            double lo_bound = 0.0, hi_excl = 0.0;
            uint32_t sat_lo = 0u, sat_hi = 0u;
            if (ins->is_signed) {
                if (iw == 1u)      { lo_bound = -128.0;        hi_excl = 128.0;        sat_lo = 0xFFFFFF80u; sat_hi = 0x7Fu; }
                else if (iw == 2u) { lo_bound = -32768.0;      hi_excl = 32768.0;      sat_lo = 0xFFFF8000u; sat_hi = 0x7FFFu; }
                else               { lo_bound = -2147483648.0; hi_excl = 2147483648.0; sat_lo = 0x80000000u; sat_hi = 0x7FFFFFFFu; }
            } else {
                lo_bound = 0.0; sat_lo = 0u;
                if (iw == 1u)      { hi_excl = 256.0;        sat_hi = 0xFFu; }
                else if (iw == 2u) { hi_excl = 65536.0;      sat_hi = 0xFFFFu; }
                else               { hi_excl = 4294967296.0; sat_hi = 0xFFFFFFFFu; }
            }

            uint32_t l_done = (*lbl_seq)++;
            if (mode == 1u || mode == 2u) {
                uint64_t lo_bits = 0u, hi_bits = 0u;
                memcpy(&lo_bits, &lo_bound, 8u);
                memcpy(&hi_bits, &hi_excl, 8u);
                uint32_t cid_lo = m68k_pool_add(pool, 8u, lo_bits);
                uint32_t cid_hi = m68k_pool_add(pool, 8u, hi_bits);

                uint32_t l_nan = (*lbl_seq)++;
                uint32_t l_lo  = (*lbl_seq)++;
                uint32_t l_hi  = (*lbl_seq)++;
                uint32_t l_ok  = (*lbl_seq)++;

                /* First check NaN via fcmp.x sn, sn; fbun */
                fprintf(out, "    fcmp.x %s, %s\n", sn, sn);
                fprintf(out, "    fbun .L%u_s%u\n", func_id, l_nan);
                /* Truncate to integer first so -0.5 -> 0.0 is in bounds for unsigned [trap]/[sat]! */
                fprintf(out, "    fintrz.x %s, %s\n", sn, tn);
                /* Check tn < lo_bound */
                fprintf(out, "    lea .Lfc_%u_%u, %%a0\n", func_id, cid_lo);
                fprintf(out, "    fcmp.d (%%a0), %s\n", tn);
                fprintf(out, "    fbolt .L%u_s%u\n", func_id, l_lo);
                /* Check tn >= hi_excl */
                fprintf(out, "    lea .Lfc_%u_%u, %%a0\n", func_id, cid_hi);
                fprintf(out, "    fcmp.d (%%a0), %s\n", tn);
                fprintf(out, "    fboge .L%u_s%u\n", func_id, l_hi);
                fprintf(out, "    bra .L%u_s%u\n", func_id, l_ok);

                fprintf(out, ".L%u_s%u:\n", func_id, l_nan);
                if (mode == 2u) {
                    fprintf(out, "    illegal\n");
                } else {
                    fprintf(out, "    moveq #0, %s\n", dn);
                    fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
                }

                fprintf(out, ".L%u_s%u:\n", func_id, l_lo);
                if (mode == 2u) {
                    fprintf(out, "    illegal\n");
                } else {
                    int64_t slo = (int64_t)(int32_t)sat_lo;
                    if (slo >= -128 && slo <= 127) fprintf(out, "    moveq #%" PRId64 ", %s\n", slo, dn);
                    else fprintf(out, "    move.l #%" PRId64 ", %s\n", slo, dn);
                    fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
                }

                fprintf(out, ".L%u_s%u:\n", func_id, l_hi);
                if (mode == 2u) {
                    fprintf(out, "    illegal\n");
                } else {
                    int64_t shi = (int64_t)(int32_t)sat_hi;
                    if (shi >= -128 && shi <= 127) fprintf(out, "    moveq #%" PRId64 ", %s\n", shi, dn);
                    else fprintf(out, "    move.l #%" PRId64 ", %s\n", shi, dn);
                    fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
                }

                fprintf(out, ".L%u_s%u:\n", func_id, l_ok);
            } else {
                fprintf(out, "    fintrz.x %s, %s\n", sn, tn);
            }

            if (ins->is_signed || iw < 4u) {
                fprintf(out, "    fmove.l %s, %s\n", tn, dn);
            } else {
                /* Unsigned 32-bit: if tn >= 2^31, subtract 2^31, fmove.l, xor 0x80000000. */
                uint32_t cid_2p31 = m68k_pool_add(pool, 8u, UINT64_C(0x41E0000000000000));
                uint32_t l_big = (*lbl_seq)++;
                fprintf(out, "    lea .Lfc_%u_%u, %%a0\n", func_id, cid_2p31);
                fprintf(out, "    fcmp.d (%%a0), %s\n", tn);
                fprintf(out, "    fboge .L%u_s%u\n", func_id, l_big);
                fprintf(out, "    fmove.l %s, %s\n", tn, dn);
                fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_big);
                fprintf(out, "    fsub.d (%%a0), %s\n", tn);
                fprintf(out, "    fmove.l %s, %s\n", tn, dn);
                fprintf(out, "    eor.l #-2147483648, %s\n", dn);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FCMP_SET: {
            /* aux_id encodes exact PIR_OP_FCMP_* - PIR_OP_FCMP_OEQ (0..11):
             * 0:OEQ 1:ONE 2:OLT 3:OLE 4:OGT 5:OGE
             * 6:UEQ 7:UNE 8:ULT 9:ULE 10:UGT 11:UGE */
            static const char *const FBR_CC[12] = {
                "fbeq", "fbogl", "fbolt", "fbole", "fbogt", "fboge",
                "fbueq", "fbne", "fbult", "fbule", "fbugt", "fbuge"
            };
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            uint32_t pred = ins->aux_id < 12u ? ins->aux_id : 0u;
            uint32_t l_true = (*lbl_seq)++;
            uint32_t l_done = (*lbl_seq)++;
            fprintf(out, "    fcmp.x %s, %s\n", m68k_reg_name(b), m68k_reg_name(a));
            fprintf(out, "    %s .L%u_s%u\n", FBR_CC[pred], func_id, l_true);
            fprintf(out, "    moveq #0, %s\n", m68k_reg_name(d));
            fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
            fprintf(out, ".L%u_s%u:\n", func_id, l_true);
            fprintf(out, "    moveq #1, %s\n", m68k_reg_name(d));
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_DMB:
            fprintf(out, "    nop\n");
            break;

        case MI_T2_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg p = ins->ops[1].u.preg;
            const char *dn = m68k_reg_name(d);
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(p));
            if (ins->width == 1u) {
                fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.b (%%a0), %s\n", dn);
            } else if (ins->width == 2u) {
                fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.w (%%a0), %s\n", dn);
            } else {
                fprintf(out, "    move.l (%%a0), %s\n", dn);
            }
            break;
        }

        case MI_T2_ATOMIC_ST: {
            MPReg v = ins->ops[0].u.preg;
            MPReg p = ins->ops[1].u.preg;
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(p));
            fprintf(out, "    move.%s %s, (%%a0)\n", m68k_size_sfx(ins->width), m68k_reg_name(v));
            break;
        }

        case MI_T2_ATOMIC_RMW: {
            MPReg d_old = ins->ops[0].u.preg;
            MPReg ptr   = ins->ops[1].u.preg;
            MPReg val   = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            const char *sfx = m68k_size_sfx(ins->width);
            MPReg t1 = pick_tmp_d(d_old, MREG_NONE, MREG_NONE);
            MPReg t2 = pick_tmp_d(d_old, t1, MREG_NONE);
            const char *on = m68k_reg_name(d_old);
            const char *t1n = m68k_reg_name(t1);
            const char *t2n = m68k_reg_name(t2);
            uint32_t l_loop = (*lbl_seq)++;

            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(ptr));
            fprintf(out, "    movea.l %s, %%a1\n", m68k_reg_name(val));
            fprintf(out, "    move.l %s, -(%%sp)\n", t1n);
            fprintf(out, "    move.l %s, -(%%sp)\n", t2n);
            fprintf(out, "    move.l %%a1, %s\n", t1n);
            if (ins->width < 4u) fprintf(out, "    moveq #0, %s\n", on);
            fprintf(out, "    move.%s (%%a0), %s\n", sfx, on);
            fprintf(out, ".L%u_s%u:\n", func_id, l_loop);
            fprintf(out, "    move.l %s, %s\n", on, t2n);

            switch (rop) {
                case PIR_RMW_XCHG:
                    fprintf(out, "    move.l %s, %s\n", t1n, t2n);
                    break;
                case PIR_RMW_ADD:
                    fprintf(out, "    add.l %s, %s\n", t1n, t2n);
                    break;
                case PIR_RMW_SUB:
                    fprintf(out, "    sub.l %s, %s\n", t1n, t2n);
                    break;
                case PIR_RMW_AND:
                    fprintf(out, "    and.l %s, %s\n", t1n, t2n);
                    break;
                case PIR_RMW_OR:
                    fprintf(out, "    or.l %s, %s\n", t1n, t2n);
                    break;
                case PIR_RMW_XOR:
                    fprintf(out, "    eor.l %s, %s\n", t1n, t2n);
                    break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            fprintf(out, "    cas.%s %s, %s, (%%a0)\n", sfx, on, t2n);
            fprintf(out, "    bne .L%u_s%u\n", func_id, l_loop);
            fprintf(out, "    move.l (%%sp)+, %s\n", t2n);
            fprintf(out, "    move.l (%%sp)+, %s\n", t1n);
            if (ins->width == 1u) fprintf(out, "    and.l #255, %s\n", on);
            else if (ins->width == 2u) fprintf(out, "    and.l #65535, %s\n", on);
            break;
        }

        case MI_T2_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg;
            MPReg d_ok  = ins->ops[1].u.preg;
            MPReg ptr   = ins->ops[2].u.preg;
            MPReg exp   = ins->ops[3].u.preg;
            MPReg des   = ins->ops[4].u.preg;
            const char *sfx = m68k_size_sfx(ins->width);
            MPReg t1 = pick_tmp_d(d_old, d_ok, MREG_NONE);
            const char *on  = m68k_reg_name(d_old);
            const char *okn = m68k_reg_name(d_ok);
            const char *t1n = m68k_reg_name(t1);

            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(ptr));
            fprintf(out, "    movea.l %s, %%a1\n", m68k_reg_name(des));
            if (d_old != exp) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(exp), on);
            fprintf(out, "    move.l %s, -(%%sp)\n", t1n);
            fprintf(out, "    move.l %%a1, %s\n", t1n);
            fprintf(out, "    cas.%s %s, %s, (%%a0)\n", sfx, on, t1n);
            fprintf(out, "    seq %s\n", okn);
            fprintf(out, "    and.l #1, %s\n", okn);
            fprintf(out, "    move.l (%%sp)+, %s\n", t1n);
            if (ins->width == 1u) fprintf(out, "    and.l #255, %s\n", on);
            else if (ins->width == 2u) fprintf(out, "    and.l #65535, %s\n", on);
            break;
        }

        case MI_T2_B:
            fprintf(out, "    bra %sBB%u_%u\n", lp, func_id, m68k_redir(ctx, ins->ops[0].u.block_id));
            break;

        case MI_T2_BC:
            fprintf(out, "    cmp.l %s, %s\n", m68k_reg_name(ins->ops[1].u.preg), m68k_reg_name(ins->ops[0].u.preg));
            fprintf(out, "    b%s %sBB%u_%u\n", m68k_cond_cc(ins->ops[2].u.cond), lp, func_id,
                    m68k_redir(ctx, ins->ops[3].u.block_id));
            break;

        case MI_T2_BCI: {
            MPReg lhs   = ins->ops[0].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm;
            MCond cc    = ins->ops[2].u.cond;
            uint32_t dst = m68k_redir(ctx, ins->ops[3].u.block_id);
            if (imm == 0) {
                fprintf(out, "    tst.l %s\n", m68k_reg_name(lhs));
            } else {
                fprintf(out, "    cmp.l #%" PRId64 ", %s\n", imm, m68k_reg_name(lhs));
            }
            fprintf(out, "    b%s %sBB%u_%u\n", m68k_cond_cc(cc), lp, func_id, dst);
            break;
        }

        case MI_T2_FBC: {
            static const char *const FBR_CC[12] = {
                "fbeq", "fbogl", "fbolt", "fbole", "fbogt", "fboge",
                "fbueq", "fbne", "fbult", "fbule", "fbugt", "fbuge"
            };
            MPReg a = ins->ops[0].u.preg;
            MPReg b = ins->ops[1].u.preg;
            uint32_t pred = ins->aux_id < 12u ? ins->aux_id : 0u;
            uint32_t dst = m68k_redir(ctx, ins->ops[2].u.block_id);
            fprintf(out, "    fcmp.x %s, %s\n", m68k_reg_name(b), m68k_reg_name(a));
            fprintf(out, "    %s %sBB%u_%u\n", FBR_CC[pred], lp, func_id, dst);
            break;
        }

        case MI_T2_BR_NZ:
            fprintf(out, "    tst.l %s\n", m68k_reg_name(ins->ops[0].u.preg));
            fprintf(out, "    bne %sBB%u_%u\n", lp, func_id, m68k_redir(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_BR_Z:
            fprintf(out, "    tst.l %s\n", m68k_reg_name(ins->ops[0].u.preg));
            fprintf(out, "    beq %sBB%u_%u\n", lp, func_id, m68k_redir(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_CALL:
            fprintf(out, "    jsr %s\n", ins->ops[0].u.sym.name);
            break;

        case MI_T2_CALL_IND:
            fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(ins->ops[0].u.preg));
            fprintf(out, "    jsr (%%a0)\n");
            break;

        case MI_T2_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            fprintf(out, "    lea .Ljt_%u_%u, %%a0\n", func_id, jtid);
            fprintf(out, "    movea.l 0(%%a0,%s.l*4), %%a0\n", m68k_reg_name(idx));
            fprintf(out, "    jmp (%%a0)\n");
            break;
        }

        case MI_T2_RET:
            fprintf(out, "    rts\n");
            break;

        case MI_T2_TRAP:
            fprintf(out, "    illegal\n");
            break;

        case MI_NOP:
            break;

        default:
            (void)mf;
            pir_asm_unexpected_op("m68k", ins->op);
    }
}

static void emit_inst_m68k_cb(void *vctx, const MFunc *mf, const MInst *ins) {
    emit_inst_m68k((M68kAsmCtx *)vctx, mf, ins);
}

static bool m68k_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    M68kAsmCtx *ctx = (M68kAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const PirFunction *fn = mf->pir_fn;
    uint32_t func_id = mf->fn_index;
    const char *lp = pir_asm_lbl_pfx(target);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;
    ctx->lbl_seq   = 0u;
    memset(&ctx->pool, 0, sizeof(ctx->pool));

    pir_asm_emit_section_directive(out, mod, target, fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    fprintf(out, ".p2align 1\n");
    pir_asm_emit_linkage(out, target, fn->linkage, fn->name, NULL);
    fputs(".type ", out);
    pir_asm_emit_sym(out, target, fn->name, NULL, NULL);
    fputs(", @function\n", out);
    pir_asm_emit_sym(out, target, fn->name, NULL, NULL);
    fputs(":\n", out);

    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_T2_B, true,
                        emit_inst_m68k_cb, ctx);

    fputs(".size ", out);
    pir_asm_emit_sym(out, target, fn->name, NULL, NULL);
    fputs(", .-", out);
    pir_asm_emit_sym(out, target, fn->name, NULL, NULL);
    fputs("\n\n", out);

    /* Emit floating-point literal pool & jump tables into .rodata (big-endian word order). */
    if (ctx->pool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, ".section .rodata\n");
        for (uint32_t i = 0u; i < ctx->pool.len; ++i) {
            fprintf(out, ".p2align 2\n");
            fprintf(out, ".Lfc_%u_%u:\n", func_id, i);
            if (ctx->pool.data[i].width == 4u) {
                uint32_t w = (uint32_t)(ctx->pool.data[i].bits & 0xFFFFFFFFu);
                fprintf(out, "    .long 0x%08" PRIx32 "\n", w);
            } else {
                uint32_t hi = (uint32_t)((ctx->pool.data[i].bits >> 32u) & 0xFFFFFFFFu);
                uint32_t lo = (uint32_t)(ctx->pool.data[i].bits & 0xFFFFFFFFu);
                fprintf(out, "    .long 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", hi, lo);
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, ".p2align 2\n");
            fprintf(out, ".Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "    .long %sBB%u_%u\n", lp, func_id, m68k_redir(ctx, jt->targets[e]));
            }
        }
        fprintf(out, "\n");
    }

    pir_const_pool_free(&ctx->pool);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_m68k_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    M68kAsmCtx *ctx = (M68kAsmCtx *)calloc(1u, sizeof(M68kAsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, NULL, m68k_emit_function);
}
