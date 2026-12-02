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

static MCond m68k_invert_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_LE: return MCOND_GT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_HI: return MCOND_LS;
        case MCOND_LS: return MCOND_HI;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return MCOND_NE;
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
    if (!is_fp) {
        for (uint32_t r = 0u; r < 8u; ++r) {
            if ((mask & (1u << (8u + r))) == 0u) continue;
            if (!first) fputc('/', out);
            first = false;
            fprintf(out, "%%a%u", r);
        }
    }
}

typedef struct {
    PirAsmBaseCtx   base;
    PirConstPool    pool;
    const uint32_t *blk_redir;
    uint32_t        lbl_seq;
    MPReg           cc_reg;     /* D-reg whose value currently determines N/Z flags (or MREG_NONE) */
    bool            cc_v_zero;  /* true iff V flag is guaranteed 0 (safe for lt/le/gt/ge) */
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
            if (m68k_is_a_reg(d)) {
                fprintf(out, "    movea.l #%" PRId64 ", %s\n", v, m68k_reg_name(d));
            } else if (v >= -128 && v <= 127) {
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
            bool post_inc = ((ins->aux_id & 1u) != 0u && m68k_is_a_reg(base) && disp == 0);
            bool no_ext   = ((ins->aux_id & 2u) != 0u);
            const char *dn = m68k_reg_name(d);
            char ea[48];
            if (post_inc) {
                snprintf(ea, sizeof(ea), "(%s)+", m68k_reg_name(base));
            } else {
                emit_mem_ea(out, base, disp, ea, sizeof(ea));
            }
            if (m68k_is_a_reg(d)) {
                fprintf(out, "    movea.l %s, %s\n", ea, dn);
            } else if (ins->width == 1u) {
                if (!ins->is_signed && !no_ext) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.b %s, %s\n", ea, dn);
                if (ins->is_signed && !no_ext) fprintf(out, "    extb.l %s\n", dn);
            } else if (ins->width == 2u) {
                if (!ins->is_signed && !no_ext) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.w %s, %s\n", ea, dn);
                if (ins->is_signed && !no_ext) fprintf(out, "    ext.l %s\n", dn);
            } else {
                fprintf(out, "    move.l %s, %s\n", ea, dn);
            }
            break;
        }

        case MI_T2_ST: {
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool post_inc = ((ins->aux_id & 1u) != 0u && m68k_is_a_reg(base) && disp == 0);
            const char *sfx = m68k_size_sfx(ins->width);
            char ea[48];
            if (post_inc) {
                snprintf(ea, sizeof(ea), "(%s)+", m68k_reg_name(base));
            } else {
                emit_mem_ea(out, base, disp, ea, sizeof(ea));
            }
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
            bool no_ext = ((ins->aux_id & 2u) != 0u);
            const char *in = m68k_reg_name(idx);
            const char *dn = m68k_reg_name(d);
            const char *an = "%a0";
            if (m68k_is_a_reg(base)) {
                an = m68k_reg_name(base);
            } else {
                fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(base));
            }
            if (m68k_is_fp_preg(d)) {
                const char *sfx = (ins->width == 8u) ? "d" : "s";
                fprintf(out, "    fmove.%s 0(%s,%s.l*%u), %s\n", sfx, an, in, sc, dn);
            } else if (ins->width == 1u) {
                if (!ins->is_signed && !no_ext && d != idx) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.b 0(%s,%s.l*%u), %s\n", an, in, sc, dn);
                if (ins->is_signed && !no_ext) fprintf(out, "    extb.l %s\n", dn);
                else if (!ins->is_signed && !no_ext && d == idx) fprintf(out, "    and.l #255, %s\n", dn);
            } else if (ins->width == 2u) {
                if (!ins->is_signed && !no_ext && d != idx) fprintf(out, "    moveq #0, %s\n", dn);
                fprintf(out, "    move.w 0(%s,%s.l*%u), %s\n", an, in, sc, dn);
                if (ins->is_signed && !no_ext) fprintf(out, "    ext.l %s\n", dn);
                else if (!ins->is_signed && !no_ext && d == idx) fprintf(out, "    and.l #65535, %s\n", dn);
            } else {
                fprintf(out, "    move.l 0(%s,%s.l*%u), %s\n", an, in, sc, dn);
            }
            break;
        }

        case MI_T2_ST_IDX: {
            MPReg base = ins->ops[1].u.preg;
            MPReg idx  = ins->ops[2].u.preg;
            uint32_t sh = (uint32_t)ins->ops[3].u.imm & 3u;
            uint32_t sc = 1u << sh;
            const char *in = m68k_reg_name(idx);
            const char *an = "%a0";
            if (m68k_is_a_reg(base)) {
                an = m68k_reg_name(base);
            } else {
                fprintf(out, "    movea.l %s, %%a0\n", m68k_reg_name(base));
            }
            if (ins->ops[0].kind == MOP_IMM) {
                const char *sfx = m68k_size_sfx(ins->width);
                int64_t v = (ins->width == 1u) ? (int64_t)(uint8_t)ins->ops[0].u.imm
                          : (ins->width == 2u) ? (int64_t)(uint16_t)ins->ops[0].u.imm
                                               : (int64_t)(int32_t)(uint32_t)ins->ops[0].u.imm;
                fprintf(out, "    move.%s #%" PRId64 ", 0(%s,%s.l*%u)\n", sfx, v, an, in, sc);
            } else {
                MPReg s = ins->ops[0].u.preg;
                if (m68k_is_fp_preg(s)) {
                    const char *sfx = (ins->width == 8u) ? "d" : "s";
                    fprintf(out, "    fmove.%s %s, 0(%s,%s.l*%u)\n", sfx, m68k_reg_name(s), an, in, sc);
                } else {
                    const char *sfx = m68k_size_sfx(ins->width);
                    fprintf(out, "    move.%s %s, 0(%s,%s.l*%u)\n", sfx, m68k_reg_name(s), an, in, sc);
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

        case MI_T2_ADD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg l = ins->ops[1].u.preg;
            MPReg r = ins->ops[2].u.preg;
            if (m68k_is_a_reg(d)) {
                if (d == l) {
                    fprintf(out, "    adda.l %s, %s\n", m68k_reg_name(r), m68k_reg_name(d));
                } else if (d == r) {
                    fprintf(out, "    adda.l %s, %s\n", m68k_reg_name(l), m68k_reg_name(d));
                } else {
                    fprintf(out, "    movea.l %s, %s\n", m68k_reg_name(l), m68k_reg_name(d));
                    fprintf(out, "    adda.l %s, %s\n", m68k_reg_name(r), m68k_reg_name(d));
                }
            } else {
                emit_gp_binop(out, "add.l", d, l, r, true, true);
            }
            break;
        }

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
                bool can_elide = (ctx->cc_reg == lhs) &&
                                 (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_MI || cc == MCOND_PL ||
                                  (ctx->cc_v_zero && (cc == MCOND_LT || cc == MCOND_LE || cc == MCOND_GT || cc == MCOND_GE)));
                if (!can_elide) fprintf(out, "    tst.l %s\n", m68k_reg_name(lhs));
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
            if (tv == fv) {
                if (d != tv) fprintf(out, "    move.l %s, %s\n", m68k_reg_name(tv), m68k_reg_name(d));
                break;
            }
            if (d == tv) {
                uint32_t l_done = (*lbl_seq)++;
                if (ctx->cc_reg != cond) fprintf(out, "    tst.l %s\n", m68k_reg_name(cond));
                fprintf(out, "    bne .L%u_s%u\n", func_id, l_done);
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(fv), m68k_reg_name(d));
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            } else if (d == fv) {
                uint32_t l_done = (*lbl_seq)++;
                if (ctx->cc_reg != cond) fprintf(out, "    tst.l %s\n", m68k_reg_name(cond));
                fprintf(out, "    beq .L%u_s%u\n", func_id, l_done);
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(tv), m68k_reg_name(d));
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            } else if (d != cond) {
                uint32_t l_done = (*lbl_seq)++;
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(fv), m68k_reg_name(d));
                fprintf(out, "    tst.l %s\n", m68k_reg_name(cond));
                fprintf(out, "    beq .L%u_s%u\n", func_id, l_done);
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(tv), m68k_reg_name(d));
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            } else {
                uint32_t l_false = (*lbl_seq)++;
                uint32_t l_done  = (*lbl_seq)++;
                if (ctx->cc_reg != cond) fprintf(out, "    tst.l %s\n", m68k_reg_name(cond));
                fprintf(out, "    beq .L%u_s%u\n", func_id, l_false);
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(tv), m68k_reg_name(d));
                fprintf(out, "    bra .L%u_s%u\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_false);
                fprintf(out, "    move.l %s, %s\n", m68k_reg_name(fv), m68k_reg_name(d));
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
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
                bool can_elide = (ctx->cc_reg == lhs) &&
                                 (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_MI || cc == MCOND_PL ||
                                  (ctx->cc_v_zero && (cc == MCOND_LT || cc == MCOND_LE || cc == MCOND_GT || cc == MCOND_GE)));
                if (!can_elide) fprintf(out, "    tst.l %s\n", m68k_reg_name(lhs));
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
            if (ctx->cc_reg != ins->ops[0].u.preg) {
                fprintf(out, "    tst.l %s\n", m68k_reg_name(ins->ops[0].u.preg));
            }
            fprintf(out, "    bne %sBB%u_%u\n", lp, func_id, m68k_redir(ctx, ins->ops[1].u.block_id));
            break;

        case MI_T2_BR_Z:
            if (ctx->cc_reg != ins->ops[0].u.preg) {
                fprintf(out, "    tst.l %s\n", m68k_reg_name(ins->ops[0].u.preg));
            }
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

static void m68k_update_cc(M68kAsmCtx *ctx, const MInst *ins) {
    switch ((int)ins->op) {
        case MI_NOP:
            return;
        case MI_T2_LI:
        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            if (!m68k_is_a_reg(d) && !m68k_is_fp_preg(d)) {
                if (ins->op == MI_T2_MOV && ins->ops[1].u.preg == d) return; /* emitted nothing */
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
            }
            /* Note: movea.l does NOT alter condition codes on M68k! */
            return;
        }
        case MI_T2_LD: {
            MPReg d = ins->ops[0].u.preg;
            if (m68k_is_a_reg(d)) return; /* movea.l doesn't modify CCR */
            if (ins->width == 4u || (ins->is_signed && (ins->aux_id & 2u) == 0u)) {
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
            } else {
                /* Subword unsigned move.b/move.w sets CCR from byte/word, not full 32-bit! */
                ctx->cc_reg    = MREG_NONE;
                ctx->cc_v_zero = false;
            }
            return;
        }
        case MI_T2_AND: case MI_T2_ANDI:
        case MI_T2_OR:  case MI_T2_ORI:
        case MI_T2_XOR: case MI_T2_XORI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: {
            MPReg d = ins->ops[0].u.preg;
            if (!m68k_is_a_reg(d)) {
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true;
            } else {
                ctx->cc_reg    = MREG_NONE;
                ctx->cc_v_zero = false;
            }
            return;
        }
        case MI_T2_ADD: case MI_T2_SUB: {
            MPReg d = ins->ops[0].u.preg;
            if (m68k_is_a_reg(d)) return; /* adda.l does not modify CCR */
            ctx->cc_reg    = d;
            ctx->cc_v_zero = false;
            return;
        }
        case MI_T2_ADDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (m68k_is_a_reg(d)) return; /* lea/adda.l/movea.l do not modify CCR */
            if (m68k_is_a_reg(s) && imm != 0 && imm >= -32768 && imm <= 32767) {
                ctx->cc_reg    = d;
                ctx->cc_v_zero = true; /* ends with move.l %a0, d */
                return;
            }
            if (imm == 0 && d == s) return; /* emitted nothing */
            ctx->cc_reg    = d;
            ctx->cc_v_zero = (imm == 0) || (ins->aux_id == 1u);
            return;
        }
        case MI_T2_ST:
        case MI_T2_ST_IDX:
            /* move.{b,w,l} to memory modifies CCR (from stored width, not necessarily 32-bit)! */
            ctx->cc_reg    = MREG_NONE;
            ctx->cc_v_zero = false;
            return;
        case MI_T2_ADJ_SP:
            /* lea/adda.l to %sp does not modify CCR */
            return;
        default:
            ctx->cc_reg    = MREG_NONE;
            ctx->cc_v_zero = false;
            return;
    }
}

static bool m68k_is_scratch_d_asm(MPReg r) {
    return r == M68K_D5 || r == M68K_D6 || r == M68K_D7;
}

static bool m68k_asm_scratch_dead_after(const MBlock *blk, uint32_t pos, MPReg r) {
    if (!m68k_is_scratch_d_asm(r)) return false;
    for (uint32_t k = pos + 1u; k < blk->insts.len; ++k) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        for (uint8_t o = 0u; o < ins->op_count; ++o) {
            if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_use && ins->ops[o].u.preg == r) {
                return false;
            }
        }
        for (uint8_t o = 0u; o < ins->op_count; ++o) {
            if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_def && ins->ops[o].u.preg == r) {
                return true;
            }
        }
    }
    return true;
}

/* Try to fold `MI_T2_LD(4, scratch, %a6/%sp, disp)` directly into the immediately following inst! */
static bool m68k_try_fold_mem_pair(M68kAsmCtx *ctx, const MFunc *mf, const MBlock *blk,
                                   uint32_t j, const MInst *ld, const MInst *nx) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    uint32_t func_id = mf->fn_index;

    if (ld->op != MI_T2_LD || ld->width != 4u || (ld->aux_id & 1u) != 0u) return false;
    MPReg sc   = ld->ops[0].u.preg;
    MPReg base = ld->ops[1].u.preg;
    int64_t disp = ld->ops[2].u.imm;
    if (!m68k_is_scratch_d_asm(sc) || !m68k_is_a_reg(base)) return false;
    if (disp < -32768 || disp > 32767) return false;

    char ea[48];
    if (disp == 0) snprintf(ea, sizeof(ea), "(%s)", m68k_reg_name(base));
    else           snprintf(ea, sizeof(ea), "%" PRId64 "(%s)", disp, m68k_reg_name(base));

    /* Case 1: `move.l d16(%a6), %d7; move.w 0(%a0,...)/move.w (%a0)` where nx uses %d7 as base! */
    if ((nx->op == MI_T2_LD || nx->op == MI_T2_ST ||
         nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
        nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == sc &&
        !(nx->op == MI_T2_ST && nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == sc) &&
        !(nx->op == MI_T2_ST_IDX && nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == sc) &&
        !((nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
          nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg == sc) &&
        (((nx->op == MI_T2_LD || nx->op == MI_T2_LD_IDX) && nx->ops[0].u.preg == sc) ||
         m68k_asm_scratch_dead_after(blk, j + 1u, sc))) {
        fprintf(out, "    movea.l %s, %%a0\n", ea);
        MInst folded = *nx;
        folded.ops[1] = mop_preg_use(M68K_A0);
        emit_inst_m68k(ctx, mf, &folded);
        m68k_update_cc(ctx, &folded);
        return true;
    }

    /* Case 2: `move.l d16(%a6), %d7; add/sub/and/or/mul %d7, %dN` (in-place on %dN) -> direct mem op! */
    if ((nx->op == MI_T2_ADD || nx->op == MI_T2_SUB || nx->op == MI_T2_AND ||
         nx->op == MI_T2_OR  || nx->op == MI_T2_MUL) &&
        m68k_asm_scratch_dead_after(blk, j + 1u, sc)) {
        MPReg d = nx->ops[0].u.preg;
        MPReg l = nx->ops[1].u.preg;
        MPReg r = nx->ops[2].u.preg;
        if (!m68k_is_a_reg(d) && d != sc) {
            bool is_comm = (nx->op != MI_T2_SUB);
            if ((d == l && r == sc) || (is_comm && d == r && l == sc)) {
                const char *mn = (nx->op == MI_T2_ADD) ? "add.l"
                               : (nx->op == MI_T2_SUB) ? "sub.l"
                               : (nx->op == MI_T2_AND) ? "and.l"
                               : (nx->op == MI_T2_OR)  ? "or.l" : "muls.l";
                fprintf(out, "    %s %s, %s\n", mn, ea, m68k_reg_name(d));
                ctx->cc_reg    = (nx->op == MI_T2_MUL) ? MREG_NONE : d;
                ctx->cc_v_zero = (nx->op == MI_T2_AND || nx->op == MI_T2_OR);
                return true;
            }
        }
    }

    /* Case 3: `move.l d16(%a6), %d7; cmp.l %d7, %dN; b<cc>` -> `cmp.l d16(%a6), %dN; b<cc>`! */
    if (nx->op == MI_T2_BC && nx->ops[1].u.preg == sc && nx->ops[0].u.preg != sc &&
        !m68k_is_a_reg(nx->ops[0].u.preg) && m68k_asm_scratch_dead_after(blk, j + 1u, sc)) {
        fprintf(out, "    cmp.l %s, %s\n", ea, m68k_reg_name(nx->ops[0].u.preg));
        fprintf(out, "    b%s %sBB%u_%u\n", m68k_cond_cc(nx->ops[2].u.cond), lp, func_id,
                m68k_redir(ctx, nx->ops[3].u.block_id));
        ctx->cc_reg    = MREG_NONE;
        ctx->cc_v_zero = false;
        return true;
    }

    /* Case 4: `move.l d16(%a6), %d7; tst.l %d7; beq/bne` -> `tst.l d16(%a6); beq/bne`! */
    if ((nx->op == MI_T2_BR_Z || nx->op == MI_T2_BR_NZ) &&
        nx->ops[0].u.preg == sc && m68k_asm_scratch_dead_after(blk, j + 1u, sc)) {
        fprintf(out, "    tst.l %s\n", ea);
        fprintf(out, "    %s %sBB%u_%u\n", (nx->op == MI_T2_BR_Z) ? "beq" : "bne",
                lp, func_id, m68k_redir(ctx, nx->ops[1].u.block_id));
        ctx->cc_reg    = MREG_NONE;
        ctx->cc_v_zero = false;
        return true;
    }

    return false;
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

    uint32_t nb = mf->blocks.len;
    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sBB%u_%u:\n", lp, func_id, b);
        ctx->cc_reg    = MREG_NONE;
        ctx->cc_v_zero = false;

        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        /* Find last two non-NOP instructions for branch inversion / fallthrough elision. */
        uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            prev_idx = last_idx;
            last_idx = j;
        }

        bool invert_pair = false;
        MInst inv_br;
        uint32_t inv_fall_tgt = UINT32_MAX;
        memset(&inv_br, 0, sizeof(inv_br));
        if (prev_idx != UINT32_MAX && last_idx != UINT32_MAX &&
            blk->insts.data[last_idx].op == MI_T2_B) {
            const MInst *cbr = &blk->insts.data[prev_idx];
            uint32_t f_tgt = m68k_redir(ctx, blk->insts.data[last_idx].ops[0].u.block_id);
            uint32_t t_tgt = UINT32_MAX;
            if (cbr->op == MI_T2_BC || cbr->op == MI_T2_BCI) {
                t_tgt = m68k_redir(ctx, cbr->ops[3].u.block_id);
            } else if (cbr->op == MI_T2_BR_Z || cbr->op == MI_T2_BR_NZ) {
                t_tgt = m68k_redir(ctx, cbr->ops[1].u.block_id);
            }
            /* Invert when t_tgt is fallthrough OR f_tgt is a loop backedge while t_tgt is forward exit! */
            if (t_tgt != UINT32_MAX &&
                (t_tgt == next_live || (f_tgt <= b && t_tgt > b))) {
                invert_pair = true;
                inv_br = *cbr;
                inv_fall_tgt = t_tgt;
                if (inv_br.op == MI_T2_BC || inv_br.op == MI_T2_BCI) {
                    inv_br.ops[2] = mop_cond(m68k_invert_cond(inv_br.ops[2].u.cond));
                    inv_br.ops[3] = mop_block(f_tgt);
                } else if (inv_br.op == MI_T2_BR_Z) {
                    inv_br.op     = MI_T2_BR_NZ;
                    inv_br.ops[1] = mop_block(f_tgt);
                } else if (inv_br.op == MI_T2_BR_NZ) {
                    inv_br.op     = MI_T2_BR_Z;
                    inv_br.ops[1] = mop_block(f_tgt);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            pir_asm_emit_dwarf_loc(out, mod, fn, &loc_st, ins->loc_idx);

            if (invert_pair && j == prev_idx) {
                emit_inst_m68k(ctx, mf, &inv_br);
                m68k_update_cc(ctx, &inv_br);
                continue;
            }
            if (invert_pair && j == last_idx) {
                if (inv_fall_tgt != next_live) {
                    fprintf(out, "    bra %sBB%u_%u\n", lp, func_id, inv_fall_tgt);
                }
                continue;
            }

            /* Fallthrough elision on trailing unconditional branch. */
            if (j == last_idx && ins->op == MI_T2_B &&
                m68k_redir(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }

            /* Try memory-operand folding with the next non-NOP instruction. */
            uint32_t nj = j + 1u;
            while (nj < blk->insts.len && blk->insts.data[nj].op == MI_NOP) nj++;
            if (nj < blk->insts.len) {
                const MInst *nx_eff = (invert_pair && nj == prev_idx) ? &inv_br : &blk->insts.data[nj];
                if (m68k_try_fold_mem_pair(ctx, mf, blk, j, ins, nx_eff)) {
                    j = nj;
                    continue;
                }
            }

            emit_inst_m68k(ctx, mf, ins);
            m68k_update_cc(ctx, ins);
        }
    }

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
