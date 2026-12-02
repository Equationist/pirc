/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * AVR 8-bit / 16-bit-pair (ATmega1280, avr-unknown-elf) ELF Assembly Emitter.
 *
 * Invariants maintained across every emitted instruction:
 *   - r1 (__zero_reg__) == 0 at all instruction boundaries (cleared after every mul).
 *   - Immediate instructions (ldi/subi/sbci/andi/ori/cpi) are only ever emitted on
 *     r16..r31 (pairs 8..15); pairs 1..7 stage cleanly through a free scratch pair.
 *   - Control flow uses 22-bit jmp / call (full 128 KiB Flash range) with local
 *     short-branch inversion so conditional branches never overflow +-64 words.
 *   - Jump tables live in .text (Flash) and dispatch via 16-bit pm() word addresses + elpm/ijmp.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx   base;
    const uint32_t *blk_redir;
    const uint32_t *blk_word_off;
    uint32_t        cur_blk;
    uint32_t        local_lbl_seq;
    bool            use_rjmp;
} AvrAsmCtx;

static bool avr_can_short_br(const AvrAsmCtx *ctx, uint32_t tgt_blk) {
    if (!ctx->blk_word_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_word_off[tgt_blk] - ctx->blk_word_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_word_off[ctx->cur_blk + 1u] - ctx->blk_word_off[tgt_blk];
    }
    return dist <= 60u;
}

static void avr_emit_cond_br(FILE *out, AvrAsmCtx *ctx, const char *bt, const char *bf,
                             const char *lp, uint32_t fn_idx, uint32_t dst_b) {
    if (avr_can_short_br(ctx, dst_b)) {
        fprintf(out, "\t%s %sBB%u_%u\n", bt, lp, fn_idx, dst_b);
    } else {
        uint32_t skip = ctx->local_lbl_seq++;
        fprintf(out, "\t%s %sbc_%u\n\t%s %sBB%u_%u\n%sbc_%u:\n",
                bf, lp, skip, ctx->use_rjmp ? "rjmp" : "jmp", lp, fn_idx, dst_b, lp, skip);
    }
}

static uint32_t redir_blk(const AvrAsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static MPReg pick_high_tmp(MPReg avoid1, MPReg avoid2, MPReg avoid3) {
    if (AVR_Z != avoid1 && AVR_Z != avoid2 && AVR_Z != avoid3) return AVR_Z;
    if (AVR_X != avoid1 && AVR_X != avoid2 && AVR_X != avoid3) return AVR_X;
    return MREG_NONE;
}

static void emit_li_pair(FILE *out, MPReg dst, uint16_t val) {
    uint32_t lo = avr_lo_reg(dst), hi = avr_hi_reg(dst);
    uint8_t blo = (uint8_t)(val & 0xFFu);
    uint8_t bhi = (uint8_t)((val >> 8u) & 0xFFu);
    if (dst >= AVR_PAIR(8)) {
        if (blo == 0u) fprintf(out, "\tmov r%u, r1\n", lo);
        else           fprintf(out, "\tldi r%u, %u\n", lo, (unsigned)blo);
        if (bhi == 0u) fprintf(out, "\tmov r%u, r1\n", hi);
        else           fprintf(out, "\tldi r%u, %u\n", hi, (unsigned)bhi);
    } else {
        /* dst is r2..r15: stage nonzero bytes through r30 (Z lo, scratch) if needed?
         * Wait: emit_li_pair can be called when dst is any pair; Z is scratch1 (never live
         * across a standalone MI_AVR_LI). */
        if (blo == 0u) {
            fprintf(out, "\tmov r%u, r1\n", lo);
        } else {
            fprintf(out, "\tldi r30, %u\n\tmov r%u, r30\n", (unsigned)blo, lo);
        }
        if (bhi == 0u) {
            fprintf(out, "\tmov r%u, r1\n", hi);
        } else if (bhi == blo) {
            fprintf(out, "\tmov r%u, r30\n", hi);
        } else {
            fprintf(out, "\tldi r30, %u\n\tmov r%u, r30\n", (unsigned)bhi, hi);
        }
    }
}

/* Add signed 16-bit immediate to a high pair (r16..r31) in place using adiw/sbiw or subi/sbci. */
static void emit_add_imm_high_inplace(FILE *out, MPReg p, uint16_t imm, uint8_t w) {
    uint32_t lo = avr_lo_reg(p), hi = avr_hi_reg(p);
    if (w == 1u) {
        uint8_t neg8 = (uint8_t)(0u - (imm & 0xFFu));
        if (neg8 != 0u) {
            fprintf(out, "\tsubi r%u, %u\n", lo, (unsigned)neg8);
        }
        return;
    }
    if (imm == 0u) return;
    if (p >= AVR_PAIR(12) && p <= AVR_PAIR(15)) {
        int16_t simm = (int16_t)imm;
        if (simm >= 1 && simm <= 63) {
            fprintf(out, "\tadiw r%u, %u\n", lo, (unsigned)simm);
            return;
        }
        if (simm >= -63 && simm <= -1) {
            fprintf(out, "\tsbiw r%u, %u\n", lo, (unsigned)(-(int)simm));
            return;
        }
    }
    uint16_t neg = (uint16_t)(0u - imm);
    uint8_t nlo = (uint8_t)(neg & 0xFFu);
    uint8_t nhi = (uint8_t)((neg >> 8u) & 0xFFu);
    if (nlo == 0u) {
        fprintf(out, "\tsubi r%u, %u\n", hi, (unsigned)nhi);
        return;
    }
    fprintf(out, "\tsubi r%u, %u\n", lo, (unsigned)nlo);
    fprintf(out, "\tsbci r%u, %u\n", hi, (unsigned)nhi);
}

static void emit_out_sp(FILE *out, MPReg src) {
    uint32_t lo = avr_lo_reg(src), hi = avr_hi_reg(src);
    fprintf(out, "\tin r0, 0x3f\n");
    fprintf(out, "\tcli\n");
    fprintf(out, "\tout 0x3e, r%u\n", hi);
    fprintf(out, "\tout 0x3f, r0\n");
    fprintf(out, "\tout 0x3d, r%u\n", lo);
}

typedef struct {
    const char *bt;
    const char *bf;
    bool        swap;
} AvrCondInfo;

static AvrCondInfo avr_cond_info(MCond cc) {
    static const AvrCondInfo TBL[16] = {
        [MCOND_EQ] = { "breq", "brne", false }, [MCOND_NE] = { "brne", "breq", false },
        [MCOND_CC] = { "brlo", "brsh", false }, [MCOND_CS] = { "brsh", "brlo", false },
        [MCOND_LT] = { "brlt", "brge", false }, [MCOND_GE] = { "brge", "brlt", false },
        [MCOND_GT] = { "brlt", "brge", true  }, [MCOND_LE] = { "brge", "brlt", true  },
        [MCOND_HI] = { "brlo", "brsh", true  }, [MCOND_LS] = { "brsh", "brlo", true  }
    };
    unsigned idx = (unsigned)cc;
    if (idx < 16u && TBL[idx].bt != NULL) return TBL[idx];
    AvrCondInfo fb = { "breq", "brne", false };
    return fb;
}

static void emit_cmp_and_cond(FILE *out, MPReg lhs, MPReg rhs, uint8_t w, MCond cc,
                              const char **out_br_true, const char **out_br_false) {
    AvrCondInfo ci = avr_cond_info(cc);
    MPReg a = ci.swap ? rhs : lhs;
    MPReg b = ci.swap ? lhs : rhs;
    fprintf(out, "\tcp r%u, r%u\n", avr_lo_reg(a), avr_lo_reg(b));
    if (w == 2u) {
        fprintf(out, "\tcpc r%u, r%u\n", avr_hi_reg(a), avr_hi_reg(b));
    }
    *out_br_true  = ci.bt;
    *out_br_false = ci.bf;
}

static void emit_cmp_imm_and_cond(FILE *out, MPReg lhs, MPReg avoid_dst, uint16_t imm,
                                  uint8_t w, MCond cc,
                                  const char **out_br_true, const char **out_br_false) {
    if (w == 1u) imm &= 0xFFu;
    /* Normalize swapped immediate comparisons (GT/LE/HI/LS) into non-swapped form when imm+1 fits. */
    if (imm != 0u) {
        if (cc == MCOND_HI) {
            if ((w == 1u && imm < 0xFFu) || (w == 2u && imm < 0xFFFFu)) {
                imm = (uint16_t)(imm + 1u);
                cc = MCOND_CS;
            }
        } else if (cc == MCOND_LS) {
            if ((w == 1u && imm < 0xFFu) || (w == 2u && imm < 0xFFFFu)) {
                imm = (uint16_t)(imm + 1u);
                cc = MCOND_CC;
            }
        } else if (cc == MCOND_GT || cc == MCOND_LE) {
            int16_t simm = (w == 1u) ? (int16_t)(int8_t)imm : (int16_t)imm;
            int16_t smax = (w == 1u) ? 127 : 32767;
            if (simm < smax) {
                imm = (uint16_t)(imm + 1u);
                if (w == 1u) imm &= 0xFFu;
                cc = (cc == MCOND_GT) ? MCOND_GE : MCOND_LT;
            }
        }
    }

    AvrCondInfo ci = avr_cond_info(cc);
    *out_br_true  = ci.bt;
    *out_br_false = ci.bf;

    if (imm == 0u) {
        if (!ci.swap) {
            if (w == 1u) {
                if (cc == MCOND_EQ || cc == MCOND_NE || cc == MCOND_LT || cc == MCOND_GE) {
                    fprintf(out, "\ttst r%u\n", avr_lo_reg(lhs));
                } else {
                    fprintf(out, "\tcp r%u, r1\n", avr_lo_reg(lhs));
                }
            } else if (cc == MCOND_LT || cc == MCOND_GE) {
                /* 16-bit signed < 0 / >= 0 depends ONLY on bit 7 of hi byte: 1-cycle tst r_hi! */
                fprintf(out, "\ttst r%u\n", avr_hi_reg(lhs));
            } else {
                fprintf(out, "\tcp r%u, r1\n\tcpc r%u, r1\n", avr_lo_reg(lhs), avr_hi_reg(lhs));
            }
        } else {
            fprintf(out, "\tcp r1, r%u\n", avr_lo_reg(lhs));
            if (w == 2u) {
                fprintf(out, "\tcpc r1, r%u\n", avr_hi_reg(lhs));
            }
        }
        return;
    }

    uint8_t blo = (uint8_t)(imm & 0xFFu);
    uint8_t bhi = (uint8_t)((imm >> 8u) & 0xFFu);
    if (!ci.swap && lhs >= AVR_PAIR(8)) {
        fprintf(out, "\tcpi r%u, %u\n", avr_lo_reg(lhs), (unsigned)blo);
        if (w == 2u) {
            if (bhi == 0u) {
                fprintf(out, "\tcpc r%u, r1\n", avr_hi_reg(lhs));
            } else {
                uint32_t tr;
                bool need_push = false;
                if (avoid_dst != MREG_NONE && avoid_dst >= AVR_PAIR(8) && avoid_dst != lhs) {
                    tr = avr_lo_reg(avoid_dst);
                } else {
                    MPReg t = (lhs == AVR_Z) ? AVR_X : AVR_Z;
                    tr = avr_lo_reg(t);
                    need_push = true;
                }
                if (need_push) fprintf(out, "\tpush r%u\n", tr);
                fprintf(out, "\tldi r%u, %u\n\tcpc r%u, r%u\n", tr, (unsigned)bhi, avr_hi_reg(lhs), tr);
                if (need_push) fprintf(out, "\tpop r%u\n", tr);
            }
        }
        return;
    }

    /* Low pair (r2..r15) or un-normalized swapped imm: borrow dead high avoid_dst if available,
     * else push/pop a scratch high byte so regalloc's spill-slot cache in X/Z is never clobbered
     * (push/pop preserve AVR SREG flags). */
    uint32_t tr;
    bool need_push = false;
    if (avoid_dst != MREG_NONE && avoid_dst >= AVR_PAIR(8) && avoid_dst != lhs) {
        tr = avr_lo_reg(avoid_dst);
    } else {
        MPReg t = (lhs == AVR_Z) ? AVR_X : AVR_Z;
        tr = avr_lo_reg(t);
        need_push = true;
    }
    if (need_push) fprintf(out, "\tpush r%u\n", tr);
    if (!ci.swap) {
        if (blo == 0u) {
            fprintf(out, "\tcp r%u, r1\n", avr_lo_reg(lhs));
        } else {
            fprintf(out, "\tldi r%u, %u\n\tcp r%u, r%u\n", tr, (unsigned)blo, avr_lo_reg(lhs), tr);
        }
        if (w == 2u) {
            if (bhi == 0u) {
                fprintf(out, "\tcpc r%u, r1\n", avr_hi_reg(lhs));
            } else {
                fprintf(out, "\tldi r%u, %u\n\tcpc r%u, r%u\n", tr, (unsigned)bhi, avr_hi_reg(lhs), tr);
            }
        }
    } else {
        if (blo == 0u) {
            fprintf(out, "\tcp r1, r%u\n", avr_lo_reg(lhs));
        } else {
            fprintf(out, "\tldi r%u, %u\n\tcp r%u, r%u\n", tr, (unsigned)blo, tr, avr_lo_reg(lhs));
        }
        if (w == 2u) {
            if (bhi == 0u) {
                fprintf(out, "\tcpc r1, r%u\n", avr_hi_reg(lhs));
            } else {
                fprintf(out, "\tldi r%u, %u\n\tcpc r%u, r%u\n", tr, (unsigned)bhi, tr, avr_hi_reg(lhs));
            }
        }
    }
    if (need_push) fprintf(out, "\tpop r%u\n", tr);
}

static void emit_ldd_base(FILE *out, MPReg d, MPReg base_reg, char bch, int64_t disp,
                          uint8_t w, bool is_signed) {
    if (w == 1u) {
        if (disp == 0) fprintf(out, "\tld r%u, %c\n", avr_lo_reg(d), bch);
        else           fprintf(out, "\tldd r%u, %c+%" PRId64 "\n", avr_lo_reg(d), bch, disp);
        if (is_signed) {
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tsbc r%u, r%u\n", hi, lo, hi, hi, hi);
        }
        return;
    }
    if (d == base_reg) {
        if (disp == 0) fprintf(out, "\tld r0, %c\n", bch);
        else           fprintf(out, "\tldd r0, %c+%" PRId64 "\n", bch, disp);
        fprintf(out, "\tldd r%u, %c+%" PRId64 "\n\tmov r%u, r0\n",
                avr_hi_reg(d), bch, disp + 1, avr_lo_reg(d));
    } else {
        if (disp == 0) fprintf(out, "\tld r%u, %c\n", avr_lo_reg(d), bch);
        else           fprintf(out, "\tldd r%u, %c+%" PRId64 "\n", avr_lo_reg(d), bch, disp);
        fprintf(out, "\tldd r%u, %c+%" PRId64 "\n", avr_hi_reg(d), bch, disp + 1);
    }
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    AvrAsmCtx *ctx = (AvrAsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI:
            emit_li_pair(out, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm);
            return;

        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
            return;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg t = (d >= AVR_PAIR(8)) ? d : AVR_Z;
            const char *lo_mod = ins->ops[1].u.sym.is_func ? "pm_lo8" : "lo8";
            const char *hi_mod = ins->ops[1].u.sym.is_func ? "pm_hi8" : "hi8";
            fprintf(out, "\tldi r%u, %s(", avr_lo_reg(t), lo_mod);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, NULL);
            if (!ins->ops[1].u.sym.is_func && ins->ops[1].u.sym.offset != 0) {
                fprintf(out, "%+" PRId64, ins->ops[1].u.sym.offset);
            }
            fputs(")\n", out);
            fprintf(out, "\tldi r%u, %s(", avr_hi_reg(t), hi_mod);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, NULL);
            if (!ins->ops[1].u.sym.is_func && ins->ops[1].u.sym.offset != 0) {
                fprintf(out, "%+" PRId64, ins->ops[1].u.sym.offset);
            }
            fputs(")\n", out);
            if (t != d) {
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(t));
            }
            return;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            bool is_progmem = (ins->aux_id != 0u);
            if (!is_progmem && disp == 0 && base == AVR_X && w == 1u) {
                fprintf(out, "\tld r%u, X\n", avr_lo_reg(d));
                if (ins->is_signed) {
                    uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
                    fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tsbc r%u, r%u\n", hi, lo, hi, hi, hi);
                }
                return;
            }
            if (!is_progmem && disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                if (base == AVR_Y || base == AVR_Z) {
                    emit_ldd_base(out, d, base, (base == AVR_Y) ? 'Y' : 'Z', disp, w, ins->is_signed);
                    return;
                }
                fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(base));
                emit_ldd_base(out, d, AVR_Z, 'Z', disp, w, ins->is_signed);
                return;
            }
            if (base != AVR_Z) {
                fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(base));
            }
            if (disp != 0) {
                emit_add_imm_high_inplace(out, AVR_Z, (uint16_t)disp, 2u);
            }
            const char *mn = is_progmem ? "lpm" : "ld";
            if (w == 1u) {
                fprintf(out, "\t%s r%u, Z\n", mn, avr_lo_reg(d));
                if (ins->is_signed) {
                    uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
                    fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tsbc r%u, r%u\n", hi, lo, hi, hi, hi);
                }
            } else if (d == AVR_Z) {
                fprintf(out, "\t%s r0, Z+\n\t%s r31, Z\n\tmov r30, r0\n", mn, mn);
            } else {
                fprintf(out, "\t%s r%u, Z+\n\t%s r%u, Z\n", mn, avr_lo_reg(d), mn, avr_hi_reg(d));
            }
            return;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg;
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            if (disp == 0 && base == AVR_X && w == 1u) {
                fprintf(out, "\tst X, r%u\n", avr_lo_reg(s));
                return;
            }
            if (disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                if (base == AVR_Y || base == AVR_Z) {
                    char bch = (base == AVR_Y) ? 'Y' : 'Z';
                    if (disp == 0) fprintf(out, "\tst %c, r%u\n", bch, avr_lo_reg(s));
                    else           fprintf(out, "\tstd %c+%" PRId64 ", r%u\n", bch, disp, avr_lo_reg(s));
                    if (w == 2u) {
                        fprintf(out, "\tstd %c+%" PRId64 ", r%u\n", bch, disp + 1, avr_hi_reg(s));
                    }
                    return;
                }
                if (s != AVR_Z) {
                    fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(base));
                    if (disp == 0) fprintf(out, "\tst Z, r%u\n", avr_lo_reg(s));
                    else           fprintf(out, "\tstd Z+%" PRId64 ", r%u\n", disp, avr_lo_reg(s));
                    if (w == 2u) {
                        fprintf(out, "\tstd Z+%" PRId64 ", r%u\n", disp + 1, avr_hi_reg(s));
                    }
                } else {
                    /* s == Z (r30:r31): preserve both Z and X across the store. */
                    if (w == 2u) {
                        fprintf(out, "\tpush r31\n\tpush r30\n\tpush r31\n\tpush r30\n");
                    } else {
                        fprintf(out, "\tpush r31\n\tpush r30\n\tpush r30\n");
                    }
                    fprintf(out, "\tmovw r30, r%u\n\tpop r0\n", avr_lo_reg(base));
                    if (disp == 0) fprintf(out, "\tst Z, r0\n");
                    else           fprintf(out, "\tstd Z+%" PRId64 ", r0\n", disp);
                    if (w == 2u) {
                        fprintf(out, "\tpop r0\n\tstd Z+%" PRId64 ", r0\n", disp + 1);
                    }
                    fprintf(out, "\tpop r30\n\tpop r31\n");
                }
                return;
            }
            if (s != AVR_Z) {
                if (base != AVR_Z) fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(base));
                if (disp != 0) emit_add_imm_high_inplace(out, AVR_Z, (uint16_t)disp, 2u);
                if (w == 1u) fprintf(out, "\tst Z, r%u\n", avr_lo_reg(s));
                else         fprintf(out, "\tst Z+, r%u\n\tst Z, r%u\n", avr_lo_reg(s), avr_hi_reg(s));
            } else {
                /* s == Z (r30:r31): stage via stack/r0 and restore Z so neither Z (regalloc
                 * MI_STORE_SLOT spill-cache src) nor X (cyc_gp / GP0) is clobbered. */
                if (w == 2u) {
                    fprintf(out, "\tpush r31\n\tpush r30\n\tpush r31\n\tpush r30\n");
                } else {
                    fprintf(out, "\tpush r31\n\tpush r30\n\tpush r30\n");
                }
                if (base != AVR_Z) fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(base));
                if (disp != 0) emit_add_imm_high_inplace(out, AVR_Z, (uint16_t)disp, 2u);
                fprintf(out, "\tpop r0\n");
                if (w == 1u) {
                    fprintf(out, "\tst Z, r0\n");
                } else {
                    fprintf(out, "\tst Z+, r0\n\tpop r0\n\tst Z, r0\n");
                }
                fprintf(out, "\tpop r30\n\tpop r31\n");
            }
            return;
        }

        case MI_AVR_PUSH: {
            MPReg p = ins->ops[0].u.preg;
            fprintf(out, "\tpush r%u\n\tpush r%u\n", avr_lo_reg(p), avr_hi_reg(p));
            return;
        }

        case MI_AVR_POP: {
            MPReg p = ins->ops[0].u.preg;
            fprintf(out, "\tpop r%u\n\tpop r%u\n", avr_hi_reg(p), avr_lo_reg(p));
            return;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            fprintf(out, "\tin r%u, 0x3d\n\tin r%u, 0x3e\n", avr_lo_reg(d), avr_hi_reg(d));
            return;
        }

        case MI_AVR_OUT_SP:
            emit_out_sp(out, ins->ops[0].u.preg);
            return;

        case MI_AVR_ADJ_SP: {
            int16_t sdelta = (int16_t)ins->ops[0].u.imm;
            if (sdelta == 0) return;
            /* Tiny SP adjustments (1..6 bytes): push r1 / pop r0 is 100% interrupt-safe
             * and strictly smaller than the 8-word in/adiw/cli/out_sp sequence. */
            if (sdelta < 0 && sdelta >= -6) {
                for (int k = 0; k < -(int)sdelta; ++k) {
                    fputs("\tpush r1\n", out);
                }
                return;
            }
            if (sdelta > 0 && sdelta <= 6) {
                for (int k = 0; k < (int)sdelta; ++k) {
                    fputs("\tpop r0\n", out);
                }
                return;
            }
            fprintf(out, "\tin r30, 0x3d\n\tin r31, 0x3e\n");
            emit_add_imm_high_inplace(out, AVR_Z, (uint16_t)sdelta, 2u);
            emit_out_sp(out, AVR_Z);
            return;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            MPReg rhs = b;
            if (d == a) {
                rhs = b;
            } else if (d == b) {
                rhs = a;
            } else {
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(a));
                rhs = b;
            }
            fprintf(out, "\tadd r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(rhs));
            if (ins->width == 2u) {
                fprintf(out, "\tadc r%u, r%u\n", avr_hi_reg(d), avr_hi_reg(rhs));
            }
            return;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            if ((ins->width == 1u && (imm & 0xFFu) == 0u) || (ins->width == 2u && imm == 0u)) {
                if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                return;
            }
            if (ins->width == 1u && ((imm & 0xFFu) == 1u || (imm & 0xFFu) == 0xFFu)) {
                if (d != s) fprintf(out, "\tmov r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                fprintf(out, "\t%s r%u\n", ((imm & 0xFFu) == 1u) ? "inc" : "dec", avr_lo_reg(d));
                return;
            }
            if (d >= AVR_PAIR(8)) {
                if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                emit_add_imm_high_inplace(out, d, imm, ins->width);
            } else if (ins->width == 2u && d == s && (imm == 1u || imm == 0xFFFFu)) {
                /* 3-cycle in-place +-1 on low pair r2..r15 without staging through Z! */
                const char *op = (imm == 1u) ? "adc" : "sbc";
                fprintf(out, "\tsec\n\t%s r%u, r1\n\t%s r%u, r1\n",
                        op, avr_lo_reg(d), op, avr_hi_reg(d));
            } else {
                MPReg t = pick_high_tmp(d, s, MREG_NONE);
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(t), avr_lo_reg(s));
                emit_add_imm_high_inplace(out, t, imm, ins->width);
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(t));
            }
            return;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (a == b) {
                fprintf(out, "\tmov r%u, r1\n", avr_lo_reg(d));
                if (ins->width == 2u) fprintf(out, "\tmov r%u, r1\n", avr_hi_reg(d));
                return;
            }
            if (d == a) {
                fprintf(out, "\tsub r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(b));
                if (ins->width == 2u) fprintf(out, "\tsbc r%u, r%u\n", avr_hi_reg(d), avr_hi_reg(b));
            } else if (d != b) {
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(a));
                fprintf(out, "\tsub r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(b));
                if (ins->width == 2u) fprintf(out, "\tsbc r%u, r%u\n", avr_hi_reg(d), avr_hi_reg(b));
            } else {
                /* d == b && d != a: preserve b using r0 (+ stack for hi byte) */
                if (ins->width == 1u) {
                    fprintf(out, "\tmov r0, r%u\n\tmov r%u, r%u\n\tsub r%u, r0\n",
                            avr_lo_reg(d), avr_lo_reg(d), avr_lo_reg(a), avr_lo_reg(d));
                } else {
                    fprintf(out, "\tpush r%u\n\tmov r0, r%u\n\tmovw r%u, r%u\n"
                                 "\tsub r%u, r0\n\tpop r0\n\tsbc r%u, r0\n",
                            avr_hi_reg(d), avr_lo_reg(d), avr_lo_reg(d), avr_lo_reg(a),
                            avr_lo_reg(d), avr_hi_reg(d));
                }
            }
            return;
        }

        case MI_AVR_MUL: {
            /* dst is early-clobber (dst != a, dst != b). */
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                fprintf(out, "\tmul r%u, r%u\n\tmov r%u, r0\n\tclr r1\n",
                        avr_lo_reg(a), avr_lo_reg(b), avr_lo_reg(d));
            } else {
                fprintf(out, "\tmul r%u, r%u\n\tmovw r%u, r0\n",
                        avr_lo_reg(a), avr_lo_reg(b), avr_lo_reg(d));
                fprintf(out, "\tmul r%u, r%u\n\tadd r%u, r0\n",
                        avr_hi_reg(a), avr_lo_reg(b), avr_hi_reg(d));
                fprintf(out, "\tmul r%u, r%u\n\tadd r%u, r0\n\tclr r1\n",
                        avr_lo_reg(a), avr_hi_reg(b), avr_hi_reg(d));
            }
            return;
        }

        case MI_AVR_MUL_WIDE: {
            /* dst_lo, dst_hi are early-clobber -> distinct from a, b and each other. */
            MPReg dl = ins->ops[0].u.preg, dh = ins->ops[1].u.preg;
            MPReg a  = ins->ops[2].u.preg, b  = ins->ops[3].u.preg;
            fprintf(out, "\tmul r%u, r%u\n\tmovw r%u, r0\n",
                    avr_lo_reg(a), avr_lo_reg(b), avr_lo_reg(dl));
            fprintf(out, "\tmul r%u, r%u\n\tmovw r%u, r0\n",
                    avr_hi_reg(a), avr_hi_reg(b), avr_lo_reg(dh));
            fprintf(out, "\tmul r%u, r%u\n\tadd r%u, r0\n\tadc r%u, r1\n\tclr r1\n\tadc r%u, r1\n",
                    avr_lo_reg(a), avr_hi_reg(b), avr_hi_reg(dl), avr_lo_reg(dh), avr_hi_reg(dh));
            fprintf(out, "\tmul r%u, r%u\n\tadd r%u, r0\n\tadc r%u, r1\n\tclr r1\n\tadc r%u, r1\n",
                    avr_hi_reg(a), avr_lo_reg(b), avr_hi_reg(dl), avr_lo_reg(dh), avr_hi_reg(dh));
            if (ins->is_signed) {
                uint32_t l1 = ctx->local_lbl_seq++;
                uint32_t l2 = ctx->local_lbl_seq++;
                fprintf(out, "\tsbrs r%u, 7\n\trjmp %smws_%u\n\tsub r%u, r%u\n\tsbc r%u, r%u\n%smws_%u:\n",
                        avr_hi_reg(a), lp, l1,
                        avr_lo_reg(dh), avr_lo_reg(b), avr_hi_reg(dh), avr_hi_reg(b), lp, l1);
                fprintf(out, "\tsbrs r%u, 7\n\trjmp %smws_%u\n\tsub r%u, r%u\n\tsbc r%u, r%u\n%smws_%u:\n",
                        avr_hi_reg(b), lp, l2,
                        avr_lo_reg(dh), avr_lo_reg(a), avr_hi_reg(dh), avr_hi_reg(a), lp, l2);
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            const char *mn = (ins->op == MI_AVR_AND) ? "and" : (ins->op == MI_AVR_OR ? "or" : "eor");
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            MPReg rhs = b;
            if (d == a) rhs = b;
            else if (d == b) rhs = a;
            else { fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(a)); rhs = b; }
            fprintf(out, "\t%s r%u, r%u\n", mn, avr_lo_reg(d), avr_lo_reg(rhs));
            if (ins->width == 2u) {
                fprintf(out, "\t%s r%u, r%u\n", mn, avr_hi_reg(d), avr_hi_reg(rhs));
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)ins->ops[2].u.imm;
            uint8_t blo = (uint8_t)(imm & 0xFFu), bhi = (uint8_t)((imm >> 8u) & 0xFFu);
            if (ins->op == MI_AVR_XORI) {
                if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                if (blo == 0xFFu) fprintf(out, "\tcom r%u\n", avr_lo_reg(d));
                if (ins->width == 2u && bhi == 0xFFu) fprintf(out, "\tcom r%u\n", avr_hi_reg(d));
                bool need_lo = (blo != 0u && blo != 0xFFu);
                bool need_hi = (ins->width == 2u && bhi != 0u && bhi != 0xFFu);
                if (need_lo || need_hi) {
                    /* AVR has no eori: load immediate bytes into free high reg + eor. */
                    MPReg t = pick_high_tmp(d, s, MREG_NONE);
                    bool push_t = (t == MREG_NONE);
                    if (push_t) {
                        t = (d == AVR_Z) ? AVR_X : AVR_Z;
                        fprintf(out, "\tpush r%u\n", avr_lo_reg(t));
                    }
                    if (need_lo) {
                        fprintf(out, "\tldi r%u, %u\n\teor r%u, r%u\n",
                                avr_lo_reg(t), (unsigned)blo, avr_lo_reg(d), avr_lo_reg(t));
                    }
                    if (need_hi) {
                        fprintf(out, "\tldi r%u, %u\n\teor r%u, r%u\n",
                                avr_lo_reg(t), (unsigned)bhi, avr_hi_reg(d), avr_lo_reg(t));
                    }
                    if (push_t) fprintf(out, "\tpop r%u\n", avr_lo_reg(t));
                }
                return;
            }
            if (ins->op == MI_AVR_ANDI) {
                if ((ins->width == 1u && blo == 0u) || (ins->width == 2u && imm == 0u)) {
                    fprintf(out, "\tmov r%u, r1\n", avr_lo_reg(d));
                    if (ins->width == 2u) fprintf(out, "\tmov r%u, r1\n", avr_hi_reg(d));
                    return;
                }
                if ((ins->width == 1u && blo == 0xFFu) || (ins->width == 2u && imm == 0xFFFFu)) {
                    if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                    return;
                }
                if (ins->width == 2u && blo == 0xFFu && bhi == 0u) {
                    if (d != s) fprintf(out, "\tmov r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                    fprintf(out, "\tmov r%u, r1\n", avr_hi_reg(d));
                    return;
                }
                if (ins->width == 2u && blo == 0u && bhi == 0xFFu) {
                    if (d != s) fprintf(out, "\tmov r%u, r%u\n", avr_hi_reg(d), avr_hi_reg(s));
                    fprintf(out, "\tmov r%u, r1\n", avr_lo_reg(d));
                    return;
                }
                if (d >= AVR_PAIR(8)) {
                    if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                    if (blo == 0u)         fprintf(out, "\tmov r%u, r1\n", avr_lo_reg(d));
                    else if (blo != 0xFFu) fprintf(out, "\tandi r%u, %u\n", avr_lo_reg(d), (unsigned)blo);
                    if (ins->width == 2u) {
                        if (bhi == 0u)         fprintf(out, "\tmov r%u, r1\n", avr_hi_reg(d));
                        else if (bhi != 0xFFu) fprintf(out, "\tandi r%u, %u\n", avr_hi_reg(d), (unsigned)bhi);
                    }
                } else {
                    MPReg t = pick_high_tmp(d, s, MREG_NONE);
                    fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(t), avr_lo_reg(s));
                    if (blo == 0u)         fprintf(out, "\tmov r%u, r1\n", avr_lo_reg(t));
                    else if (blo != 0xFFu) fprintf(out, "\tandi r%u, %u\n", avr_lo_reg(t), (unsigned)blo);
                    if (ins->width == 2u) {
                        if (bhi == 0u)         fprintf(out, "\tmov r%u, r1\n", avr_hi_reg(t));
                        else if (bhi != 0xFFu) fprintf(out, "\tandi r%u, %u\n", avr_hi_reg(t), (unsigned)bhi);
                    }
                    fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(t));
                }
                return;
            }
            /* MI_AVR_ORI */
            if ((ins->width == 1u && blo == 0u) || (ins->width == 2u && imm == 0u)) {
                if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                return;
            }
            if (d >= AVR_PAIR(8)) {
                if (d != s) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
                if (blo != 0u) fprintf(out, "\tori r%u, %u\n", avr_lo_reg(d), (unsigned)blo);
                if (ins->width == 2u && bhi != 0u) fprintf(out, "\tori r%u, %u\n", avr_hi_reg(d), (unsigned)bhi);
            } else {
                MPReg t = pick_high_tmp(d, s, MREG_NONE);
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(t), avr_lo_reg(s));
                if (blo != 0u) fprintf(out, "\tori r%u, %u\n", avr_lo_reg(t), (unsigned)blo);
                if (ins->width == 2u && bhi != 0u) fprintf(out, "\tori r%u, %u\n", avr_hi_reg(t), (unsigned)bhi);
                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(t));
            }
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t amt = (uint32_t)ins->ops[2].u.imm;
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            if (ins->width == 2u && amt == 15u) {
                if (ins->op == MI_AVR_SARI) {
                    /* Sign-bit broadcast: 3 cyc (d==s) or 4 cyc (d!=s) instead of 11 cyc! */
                    if (d == s) {
                        fprintf(out, "\tlsl r%u\n\tsbc r%u, r%u\n\tmov r%u, r%u\n", hi, hi, hi, lo, hi);
                    } else {
                        fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tsbc r%u, r%u\n\tmov r%u, r%u\n",
                                lo, avr_hi_reg(s), lo, lo, lo, hi, lo);
                    }
                    return;
                }
                if (ins->op == MI_AVR_SHRI) {
                    if (d == s) {
                        fprintf(out, "\tlsl r%u\n\tmov r%u, r1\n\trol r%u\n\tmov r%u, r1\n", hi, lo, lo, hi);
                    } else {
                        fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tmov r%u, r1\n\trol r%u\n\tmov r%u, r1\n",
                                lo, avr_hi_reg(s), lo, lo, lo, hi);
                    }
                    return;
                }
                if (ins->op == MI_AVR_SHLI) {
                    if (d == s) {
                        fprintf(out, "\tror r%u\n\tmov r%u, r1\n\tror r%u\n\tmov r%u, r1\n", lo, hi, hi, lo);
                    } else {
                        fprintf(out, "\tmov r%u, r%u\n\tror r%u\n\tmov r%u, r1\n\tror r%u\n\tmov r%u, r1\n",
                                hi, avr_lo_reg(s), hi, hi, hi, lo);
                    }
                    return;
                }
            }
            if (ins->width == 1u) {
                if (d != s) fprintf(out, "\tmov r%u, r%u\n", lo, avr_lo_reg(s));
                if (amt == 7u) {
                    if (ins->op == MI_AVR_SARI) {
                        fprintf(out, "\tlsl r%u\n\tsbc r%u, r%u\n", lo, lo, lo);
                        return;
                    }
                    if (ins->op == MI_AVR_SHRI) {
                        fprintf(out, "\tlsl r%u\n\tmov r%u, r1\n\trol r%u\n", lo, lo, lo);
                        return;
                    }
                    if (ins->op == MI_AVR_SHLI) {
                        fprintf(out, "\tror r%u\n\tmov r%u, r1\n\tror r%u\n", lo, lo, lo);
                        return;
                    }
                }
                if (amt == 4u && d >= AVR_PAIR(8) && ins->op != MI_AVR_SARI) {
                    fprintf(out, "\tswap r%u\n\tandi r%u, %u\n",
                            lo, lo, (ins->op == MI_AVR_SHRI) ? 15u : 240u);
                    return;
                }
                const char *mn = (ins->op == MI_AVR_SHLI) ? "lsl"
                               : (ins->op == MI_AVR_SHRI) ? "lsr" : "asr";
                for (uint32_t k = 0u; k < amt; ++k) fprintf(out, "\t%s r%u\n", mn, lo);
            } else {
                if (d != s) fprintf(out, "\tmovw r%u, r%u\n", lo, avr_lo_reg(s));
                if (amt >= 8u) {
                    if (ins->op == MI_AVR_SHLI) {
                        fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r1\n", hi, lo, lo);
                        for (uint32_t k = 8u; k < amt; ++k) fprintf(out, "\tlsl r%u\n", hi);
                    } else if (ins->op == MI_AVR_SHRI) {
                        fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r1\n", lo, hi, hi);
                        for (uint32_t k = 8u; k < amt; ++k) fprintf(out, "\tlsr r%u\n", lo);
                    } else {
                        fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tsbc r%u, r%u\n", lo, hi, hi, hi, hi);
                        for (uint32_t k = 8u; k < amt; ++k) fprintf(out, "\tasr r%u\n", lo);
                    }
                } else {
                    for (uint32_t k = 0u; k < amt; ++k) {
                        if (ins->op == MI_AVR_SHLI)      fprintf(out, "\tlsl r%u\n\trol r%u\n", lo, hi);
                        else if (ins->op == MI_AVR_SHRI) fprintf(out, "\tlsr r%u\n\tror r%u\n", hi, lo);
                        else                             fprintf(out, "\tasr r%u\n\tror r%u\n", hi, lo);
                    }
                }
            }
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            /* dst is early-clobber. Use r0 as loop counter. */
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, cnt = ins->ops[2].u.preg;
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            uint32_t l_lp = ctx->local_lbl_seq++;
            uint32_t l_dn = ctx->local_lbl_seq++;
            fprintf(out, "\tmov r0, r%u\n", avr_lo_reg(cnt));
            if (d != a) fprintf(out, "\tmovw r%u, r%u\n", lo, avr_lo_reg(a));
            fprintf(out, "\ttst r0\n\tbreq %ssh_%u\n%ssh_%u:\n", lp, l_dn, lp, l_lp);
            if (ins->width == 1u) {
                const char *mn = (ins->op == MI_AVR_SHL) ? "lsl"
                               : (ins->op == MI_AVR_SHR) ? "lsr" : "asr";
                fprintf(out, "\t%s r%u\n", mn, lo);
            } else if (ins->op == MI_AVR_SHL) {
                fprintf(out, "\tlsl r%u\n\trol r%u\n", lo, hi);
            } else if (ins->op == MI_AVR_SHR) {
                fprintf(out, "\tlsr r%u\n\tror r%u\n", hi, lo);
            } else {
                fprintf(out, "\tasr r%u\n\tror r%u\n", hi, lo);
            }
            fprintf(out, "\tdec r0\n\tbrne %ssh_%u\n%ssh_%u:\n", lp, l_lp, lp, l_dn);
            return;
        }

        case MI_AVR_FSHR16I: {
            /* d = (a >> k) | (b << (16 - k)), with ops[1]=b (hi), ops[2]=a (lo), ops[3]=k (1..15). */
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg, a = ins->ops[2].u.preg;
            uint32_t k = (uint32_t)ins->ops[3].u.imm & 15u;
            uint32_t dl = avr_lo_reg(d), dh = avr_hi_reg(d);
            uint32_t al = avr_lo_reg(a), ah = avr_hi_reg(a);
            uint32_t bl = avr_lo_reg(b), bh = avr_hi_reg(b);
            if (k == 8u) {
                if (d == a && d == b) {
                    fprintf(out, "\tmov r0, r%u\n\tmov r%u, r%u\n\tmov r%u, r0\n", dl, dl, dh, dh);
                } else if (d == b) {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r%u\n", dh, bl, dl, ah);
                } else {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r%u\n", dl, ah, dh, bl);
                }
            } else if (k >= 1u && k <= 4u) {
                fprintf(out, "\tmov r0, r%u\n", bl);
                if (d != a) fprintf(out, "\tmovw r%u, r%u\n", dl, al);
                for (uint32_t i = 0u; i < k; ++i) {
                    fprintf(out, "\tlsr r0\n\tror r%u\n\tror r%u\n", dh, dl);
                }
            } else if (k >= 12u && k <= 15u) {
                uint32_t s = 16u - k;
                fprintf(out, "\tmov r0, r%u\n", ah);
                if (d != b) fprintf(out, "\tmovw r%u, r%u\n", dl, bl);
                for (uint32_t i = 0u; i < s; ++i) {
                    fprintf(out, "\tlsl r0\n\trol r%u\n\trol r%u\n", dl, dh);
                }
            } else if (k >= 5u && k <= 7u) {
                uint32_t s = 8u - k;
                fprintf(out, "\tmov r0, r%u\n", al);
                if (d == a && d == b) {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r0\n", dl, dh, dh);
                } else if (d == b) {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r%u\n", dh, bl, dl, ah);
                } else {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r%u\n", dl, ah, dh, bl);
                }
                for (uint32_t i = 0u; i < s; ++i) {
                    fprintf(out, "\tlsl r0\n\trol r%u\n\trol r%u\n", dl, dh);
                }
            } else {
                /* 9 <= k <= 11 */
                uint32_t r = k - 8u;
                fprintf(out, "\tmov r0, r%u\n", bh);
                if (d == a && d == b) {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r0\n", dh, dl, dl);
                } else if (d == b) {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r%u\n", dh, bl, dl, ah);
                } else {
                    fprintf(out, "\tmov r%u, r%u\n\tmov r%u, r%u\n", dl, ah, dh, bl);
                }
                for (uint32_t i = 0u; i < r; ++i) {
                    fprintf(out, "\tlsr r0\n\tror r%u\n\tror r%u\n", dh, dl);
                }
            }
            return;
        }

        case MI_AVR_ADD_CY: {
            MPReg d = ins->ops[0].u.preg, h0 = ins->ops[1].u.preg;
            MPReg ca = ins->ops[2].u.preg, cb = ins->ops[3].u.preg;
            fprintf(out, "\tcp r%u, r%u\n\tcpc r%u, r%u\n",
                    avr_lo_reg(ca), avr_lo_reg(cb), avr_hi_reg(ca), avr_hi_reg(cb));
            if (d != h0) fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(h0));
            const char *mn = ins->is_signed ? "sbc" : "adc";
            fprintf(out, "\t%s r%u, r1\n\t%s r%u, r1\n", mn, avr_lo_reg(d), mn, avr_hi_reg(d));
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmov r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(s));
            fprintf(out, "\tmov r%u, r1\n", avr_hi_reg(d));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t lo = avr_lo_reg(d), hi = avr_hi_reg(d);
            if (d != s) fprintf(out, "\tmov r%u, r%u\n", lo, avr_lo_reg(s));
            fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tsbc r%u, r%u\n", hi, lo, hi, hi, hi);
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            if (ins->width == 2u && ins->ops[2].kind == MOP_IMM &&
                (uint16_t)ins->ops[2].u.imm == 0u && ins->ops[3].u.cond == MCOND_LT) {
                /* Branchless 16-bit sign-bit extract (a <s 0): 4-5 cycles, 0 branches! */
                uint32_t dlo = avr_lo_reg(d), dhi = avr_hi_reg(d);
                if (d == a) {
                    fprintf(out, "\tlsl r%u\n\tmov r%u, r1\n\trol r%u\n\tmov r%u, r1\n",
                            dhi, dlo, dlo, dhi);
                } else {
                    fprintf(out, "\tmov r%u, r%u\n\tlsl r%u\n\tmov r%u, r1\n\trol r%u\n\tmov r%u, r1\n",
                            dlo, avr_hi_reg(a), dlo, dlo, dlo, dhi);
                }
                return;
            }
            const char *bt = NULL, *bf = NULL;
            if (ins->ops[2].kind == MOP_IMM) {
                emit_cmp_imm_and_cond(out, a, d, (uint16_t)ins->ops[2].u.imm,
                                      ins->width, ins->ops[3].u.cond, &bt, &bf);
            } else {
                emit_cmp_and_cond(out, a, ins->ops[2].u.preg,
                                  ins->width, ins->ops[3].u.cond, &bt, &bf);
            }
            if (strcmp(bt, "brlo") == 0) {
                /* C == 1 iff true; mov preserves SREG -> 3 cycles, 0 branches! */
                fprintf(out, "\tmov r%u, r1\n\trol r%u\n\tmov r%u, r1\n",
                        avr_lo_reg(d), avr_lo_reg(d), avr_hi_reg(d));
                return;
            }
            if (strcmp(bt, "brsh") == 0) {
                /* C == 0 iff true; sbc r,r = -C (0 or 0xFF); inc -> 1 or 0 -> 3 cycles, 0 branches! */
                fprintf(out, "\tsbc r%u, r%u\n\tinc r%u\n\tmov r%u, r1\n",
                        avr_lo_reg(d), avr_lo_reg(d), avr_lo_reg(d), avr_hi_reg(d));
                return;
            }
            uint32_t lbl = ctx->local_lbl_seq++;
            /* mov preserves SREG flags! */
            fprintf(out, "\tmov r%u, r1\n\tmov r%u, r1\n\t%s %scm_%u\n\tinc r%u\n%scm_%u:\n",
                    avr_lo_reg(d), avr_hi_reg(d), bf, lp, lbl, avr_lo_reg(d), lp, lbl);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (d == tv && d == fv) return;
            if (d == fv) {
                uint32_t l_e = ctx->local_lbl_seq++;
                fprintf(out, "\ttst r%u\n\tbreq %ssl_%u\n\tmovw r%u, r%u\n%ssl_%u:\n",
                        avr_lo_reg(cond), lp, l_e, avr_lo_reg(d), avr_lo_reg(tv), lp, l_e);
                return;
            }
            if (d == tv) {
                uint32_t l_e = ctx->local_lbl_seq++;
                fprintf(out, "\ttst r%u\n\tbrne %ssl_%u\n\tmovw r%u, r%u\n%ssl_%u:\n",
                        avr_lo_reg(cond), lp, l_e, avr_lo_reg(d), avr_lo_reg(fv), lp, l_e);
                return;
            }
            uint32_t l_t = ctx->local_lbl_seq++;
            uint32_t l_e = ctx->local_lbl_seq++;
            fprintf(out, "\ttst r%u\n\tbrne %ssl_%u\n", avr_lo_reg(cond), lp, l_t);
            fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(fv));
            fprintf(out, "\trjmp %ssl_%u\n%ssl_%u:\n", lp, l_e, lp, l_t);
            fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d), avr_lo_reg(tv));
            fprintf(out, "%ssl_%u:\n", lp, l_e);
            return;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg;
            bool save_z = (ptr != AVR_Z && d != AVR_Z);
            fprintf(out, "\tin r0, 0x3f\n\tpush r0\n\tcli\n");
            if (save_z) fprintf(out, "\tpush r31\n\tpush r30\n");
            if (ptr != AVR_Z) fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(ptr));
            if (ins->width == 1u) {
                fprintf(out, "\tld r%u, Z\n", avr_lo_reg(d));
            } else if (d == AVR_Z) {
                fprintf(out, "\tld r0, Z\n\tldd r31, Z+1\n\tmov r30, r0\n");
            } else {
                fprintf(out, "\tld r%u, Z\n\tldd r%u, Z+1\n", avr_lo_reg(d), avr_hi_reg(d));
            }
            if (save_z) fprintf(out, "\tpop r30\n\tpop r31\n");
            fprintf(out, "\tpop r0\n\tout 0x3f, r0\n");
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg val = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg;
            fprintf(out, "\tin r0, 0x3f\n\tpush r0\n\tcli\n");
            if (ptr == AVR_Z) {
                if (ins->width == 1u) fprintf(out, "\tst Z, r%u\n", avr_lo_reg(val));
                else                  fprintf(out, "\tst Z, r%u\n\tstd Z+1, r%u\n", avr_lo_reg(val), avr_hi_reg(val));
            } else if (val != AVR_Z) {
                fprintf(out, "\tpush r31\n\tpush r30\n\tmovw r30, r%u\n", avr_lo_reg(ptr));
                if (ins->width == 1u) fprintf(out, "\tst Z, r%u\n", avr_lo_reg(val));
                else                  fprintf(out, "\tst Z, r%u\n\tstd Z+1, r%u\n", avr_lo_reg(val), avr_hi_reg(val));
                fprintf(out, "\tpop r30\n\tpop r31\n");
            } else {
                fprintf(out, "\tpush r27\n\tpush r26\n");
                if (ptr != AVR_X) fprintf(out, "\tmovw r26, r%u\n", avr_lo_reg(ptr));
                if (ins->width == 1u) fprintf(out, "\tst X, r30\n");
                else                  fprintf(out, "\tst X+, r30\n\tst X, r31\n");
                fprintf(out, "\tpop r26\n\tpop r27\n");
            }
            fprintf(out, "\tpop r0\n\tout 0x3f, r0\n");
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            /* Pinned in isel: old=r24:r25, ptr=r22:r23, val=r20:r21; X and Z are free! */
            MPReg old_r = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg, val = ins->ops[2].u.preg;
            uint8_t w = ins->width;
            fprintf(out, "\tin r0, 0x3f\n\tpush r0\n\tcli\n");
            fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(ptr));
            if (w == 1u) {
                fprintf(out, "\tld r%u, Z\n\tmov r26, r%u\n", avr_lo_reg(old_r), avr_lo_reg(old_r));
            } else {
                fprintf(out, "\tld r%u, Z+\n\tld r%u, Z\n\tmovw r26, r%u\n",
                        avr_lo_reg(old_r), avr_hi_reg(old_r), avr_lo_reg(old_r));
            }
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_ADD:
                    fprintf(out, "\tadd r26, r%u\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\tadc r27, r%u\n", avr_hi_reg(val));
                    break;
                case PIR_RMW_SUB:
                    fprintf(out, "\tsub r26, r%u\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\tsbc r27, r%u\n", avr_hi_reg(val));
                    break;
                case PIR_RMW_AND:
                    fprintf(out, "\tand r26, r%u\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\tand r27, r%u\n", avr_hi_reg(val));
                    break;
                case PIR_RMW_OR:
                    fprintf(out, "\tor r26, r%u\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\tor r27, r%u\n", avr_hi_reg(val));
                    break;
                case PIR_RMW_XOR:
                    fprintf(out, "\teor r26, r%u\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\teor r27, r%u\n", avr_hi_reg(val));
                    break;
                case PIR_RMW_XCHG:
                    fprintf(out, "\tmovw r26, r%u\n", avr_lo_reg(val));
                    break;
                case PIR_RMW_NAND:
                    fprintf(out, "\tand r26, r%u\n\tcom r26\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\tand r27, r%u\n\tcom r27\n", avr_hi_reg(val));
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_U: {
                    uint32_t l_keep = ctx->local_lbl_seq++;
                    const char *br_keep = ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_S) ? "brlt"
                                        : ((PirRmwOp)ins->aux_id == PIR_RMW_MAX_S) ? "brge"
                                        : ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_U) ? "brlo" : "brsh";
                    fprintf(out, "\tcp r26, r%u\n", avr_lo_reg(val));
                    if (w == 2u) fprintf(out, "\tcpc r27, r%u\n", avr_hi_reg(val));
                    fprintf(out, "\t%s %srmw_%u\n", br_keep, lp, l_keep);
                    if (w == 1u) fprintf(out, "\tmov r26, r%u\n", avr_lo_reg(val));
                    else         fprintf(out, "\tmovw r26, r%u\n", avr_lo_reg(val));
                    fprintf(out, "%srmw_%u:\n", lp, l_keep);
                    break;
                }
            }
            fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(ptr));
            if (w == 1u) fprintf(out, "\tst Z, r26\n");
            else         fprintf(out, "\tst Z+, r26\n\tst Z, r27\n");
            fprintf(out, "\tpop r0\n\tout 0x3f, r0\n");
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            /* Pinned in isel: old=r24:r25, ok=r22:r23, ptr=r20:r21, exp=r18:r19, des=r14:r15. */
            MPReg old_r = ins->ops[0].u.preg, ok_r = ins->ops[1].u.preg;
            MPReg ptr = ins->ops[2].u.preg, exp_r = ins->ops[3].u.preg, des_r = ins->ops[4].u.preg;
            uint8_t w = ins->width;
            uint32_t l_no = ctx->local_lbl_seq++;
            fprintf(out, "\tin r0, 0x3f\n\tpush r0\n\tcli\n");
            fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(ptr));
            if (w == 1u) {
                fprintf(out, "\tld r%u, Z\n", avr_lo_reg(old_r));
            } else {
                fprintf(out, "\tld r%u, Z+\n\tld r%u, Z\n", avr_lo_reg(old_r), avr_hi_reg(old_r));
            }
            fprintf(out, "\tmov r%u, r1\n\tmov r%u, r1\n", avr_lo_reg(ok_r), avr_hi_reg(ok_r));
            fprintf(out, "\tcp r%u, r%u\n", avr_lo_reg(old_r), avr_lo_reg(exp_r));
            if (w == 2u) fprintf(out, "\tcpc r%u, r%u\n", avr_hi_reg(old_r), avr_hi_reg(exp_r));
            fprintf(out, "\tbrne %scas_%u\n", lp, l_no);
            fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(ptr));
            if (w == 1u) fprintf(out, "\tst Z, r%u\n", avr_lo_reg(des_r));
            else         fprintf(out, "\tst Z+, r%u\n\tst Z, r%u\n", avr_lo_reg(des_r), avr_hi_reg(des_r));
            fprintf(out, "\tinc r%u\n%scas_%u:\n", avr_lo_reg(ok_r), lp, l_no);
            fprintf(out, "\tpop r0\n\tout 0x3f, r0\n");
            return;
        }

        case MI_AVR_JMP:
            fprintf(out, "\t%s %sBB%u_%u\n", ctx->use_rjmp ? "rjmp" : "jmp",
                    lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t dst_b = redir_blk(ctx, ins->ops[1].u.block_id);
            if (ins->width == 1u) {
                fprintf(out, "\ttst r%u\n", avr_lo_reg(r));
            } else {
                fprintf(out, "\tmov r0, r%u\n\tor r0, r%u\n", avr_lo_reg(r), avr_hi_reg(r));
            }
            const char *bt = (ins->op == MI_AVR_BR_NZ) ? "brne" : "breq";
            const char *bf = (ins->op == MI_AVR_BR_NZ) ? "breq" : "brne";
            avr_emit_cond_br(out, ctx, bt, bf, lp, mf->fn_index, dst_b);
            return;
        }

        case MI_AVR_BR_CMP: {
            const char *bt = NULL, *bf = NULL;
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            if (ins->ops[1].kind == MOP_IMM) {
                emit_cmp_imm_and_cond(out, ins->ops[0].u.preg, MREG_NONE,
                                      (uint16_t)ins->ops[1].u.imm,
                                      ins->width, ins->ops[2].u.cond, &bt, &bf);
            } else {
                emit_cmp_and_cond(out, ins->ops[0].u.preg, ins->ops[1].u.preg,
                                  ins->width, ins->ops[2].u.cond, &bt, &bf);
            }
            avr_emit_cond_br(out, ctx, bt, bf, lp, mf->fn_index, dst_b);
            return;
        }

        case MI_AVR_CALL:
            fputs("\tcall ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, NULL);
            fputc('\n', out);
            return;

        case MI_AVR_ICALL: {
            MPReg fn_r = ins->ops[0].u.preg;
            if (fn_r != AVR_Z) fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(fn_r));
            fputs("\ticall\n", out);
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t l_ok = ctx->local_lbl_seq++;

            /* Bounds check: if (uint16_t)idx >= num_entries -> rjmp/jmp default. */
            if (idx != AVR_Z) fprintf(out, "\tmovw r30, r%u\n", avr_lo_reg(idx));
            fprintf(out, "\tcpi r30, %u\n", (unsigned)(jt->num_entries & 0xFFu));
            fprintf(out, "\tldi r26, %u\n", (unsigned)((jt->num_entries >> 8u) & 0xFFu));
            fprintf(out, "\tcpc r31, r26\n");
            fprintf(out, "\tbrlo %ssw_%u\n", lp, l_ok);
            fprintf(out, "\t%s %sBB%u_%u\n", ctx->use_rjmp ? "rjmp" : "jmp", lp, mf->fn_index, def_b);
            fprintf(out, "%ssw_%u:\n", lp, l_ok);

            /* Word address of entry = pm(JT) + idx; byte address in RAMPZ:Z = 2 * word_addr. */
            fprintf(out, "\tldi r26, pm_lo8(%sJT%u_%u)\n", lp, mf->fn_index, jtid);
            fprintf(out, "\tldi r27, pm_hi8(%sJT%u_%u)\n", lp, mf->fn_index, jtid);
            fprintf(out, "\tadd r30, r26\n\tadc r31, r27\n");
            fprintf(out, "\tclr r0\n\tlsl r30\n\trol r31\n\trol r0\n");
            fprintf(out, "\tout 0x3b, r0\n");
            fprintf(out, "\telpm r0, Z+\n\telpm r31, Z\n\tmov r30, r0\n\tijmp\n");
            return;
        }

        case MI_AVR_RET:
            fputs("\tret\n", out);
            return;

        case MI_AVR_TRAP:
            fputs("\tcall __pir_avr_trap\n", out);
            return;

        default:
            pir_asm_unexpected_op("avr", ins->op);
    }
}

static uint32_t avr_estimate_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_LI:          return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 2u : 4u;
        case MI_AVR_MOV:         return 1u;
        case MI_AVR_SYM_ADDR:    return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 2u : 3u;
        case MI_AVR_LD: {
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            bool pm = (ins->aux_id != 0u);
            if (!pm && disp >= 0 && disp + (int64_t)(w - 1u) <= 63) {
                uint32_t base_c = (ins->ops[1].u.preg == AVR_Y || ins->ops[1].u.preg == AVR_Z) ? 0u : 1u;
                return base_c + ((w == 1u) ? (ins->is_signed ? 4u : 1u) : 3u);
            }
            return 8u;
        }
        case MI_AVR_ST: {
            int64_t disp = ins->ops[2].u.imm;
            uint8_t w = ins->width;
            if (disp >= 0 && disp + (int64_t)(w - 1u) <= 63 && ins->ops[0].u.preg != AVR_Z) {
                uint32_t base_c = (ins->ops[1].u.preg == AVR_Y || ins->ops[1].u.preg == AVR_Z) ? 0u : 1u;
                return base_c + w;
            }
            return 14u;
        }
        case MI_AVR_PUSH:        return 2u;
        case MI_AVR_POP:         return 2u;
        case MI_AVR_IN_SP:       return 2u;
        case MI_AVR_OUT_SP:      return 5u;
        case MI_AVR_ADJ_SP:      return 9u;
        case MI_AVR_ADD:         return (ins->ops[0].u.preg == ins->ops[1].u.preg || ins->ops[0].u.preg == ins->ops[2].u.preg) ? ins->width : (uint32_t)(1u + ins->width);
        case MI_AVR_ADDI:        return (ins->ops[0].u.preg >= AVR_PAIR(8)) ? 3u : 4u;
        case MI_AVR_SUB:         return (ins->ops[0].u.preg == ins->ops[2].u.preg && ins->ops[0].u.preg != ins->ops[1].u.preg) ? 6u : (uint32_t)(1u + ins->width);
        case MI_AVR_MUL:         return (ins->width == 1u) ? 3u : 7u;
        case MI_AVR_MUL_WIDE:    return 26u;
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:         return (ins->ops[0].u.preg == ins->ops[1].u.preg || ins->ops[0].u.preg == ins->ops[2].u.preg) ? ins->width : (uint32_t)(1u + ins->width);
        case MI_AVR_ANDI:
        case MI_AVR_ORI:         return 4u;
        case MI_AVR_XORI:        return 7u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t amt = (uint32_t)ins->ops[2].u.imm;
            if (ins->width == 2u && amt == 15u) return 6u;
            if (ins->width == 1u) return (amt == 7u) ? 4u : (1u + amt);
            if (amt >= 8u) return 5u + (amt - 8u);
            return 1u + 2u * amt;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 9u;
        case MI_AVR_FSHR16I:     return 15u;
        case MI_AVR_ADD_CY:      return 5u;
        case MI_AVR_ZEXT8:       return 2u;
        case MI_AVR_SEXT8:       return 4u;
        case MI_AVR_CMP_SET:     return (ins->ops[2].kind == MOP_PREG) ? 7u : 12u;
        case MI_AVR_SELECT:      return 6u;
        case MI_AVR_ATOMIC_LD:   return 13u;
        case MI_AVR_ATOMIC_ST:   return 13u;
        case MI_AVR_ATOMIC_RMW:  return 18u;
        case MI_AVR_ATOMIC_CAS:  return 19u;
        case MI_AVR_JMP:         return 2u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 5u;
        case MI_AVR_BR_CMP:
            if (ins->ops[1].kind == MOP_PREG) return 5u;
            if ((uint16_t)ins->ops[1].u.imm == 0u) return 5u;
            return 10u;
        case MI_AVR_CALL:        return 2u;
        case MI_AVR_ICALL:       return 2u;
        case MI_AVR_SWITCH_TBL:  return 22u;
        case MI_AVR_RET:         return 1u;
        case MI_AVR_TRAP:        return 2u;
        default:                 return 8u;
    }
}

static bool avr_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    AvrAsmCtx *ctx = (AvrAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;

    pir_asm_emit_func_prologue(out, mod, target, mf, 1u, "@", NULL);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_word_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_word_off) abort();
    uint32_t est_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_word_off[b] = est_words;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            est_words += avr_estimate_inst_words(&blk->insts.data[j]);
        }
    }
    blk_word_off[nb] = est_words;
    ctx->blk_word_off = blk_word_off;
    ctx->use_rjmp     = (est_words <= 1800u);

    PirDwarfLocState dloc;
    memset(&dloc, 0, sizeof(dloc));

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        if (b > 0u) {
            fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);
        }
        uint32_t next_b = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) { next_b = nb_i; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t n = blk->insts.len;
        if (n == 0u) continue;

        uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
        for (uint32_t j = n; j-- > 0u; ) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            if (last_idx == UINT32_MAX) last_idx = j;
            else { prev_idx = j; break; }
        }

        bool invert_br = false;
        bool skip_last_jmp = false;
        uint32_t inv_tgt_blk = UINT32_MAX;
        if (last_idx != UINT32_MAX && blk->insts.data[last_idx].op == MI_AVR_JMP) {
            uint32_t f_b = redir_blk(ctx, blk->insts.data[last_idx].ops[0].u.block_id);
            if (f_b == next_b) {
                skip_last_jmp = true;
            } else if (prev_idx != UINT32_MAX) {
                MOpcode pop = blk->insts.data[prev_idx].op;
                if (pop == MI_AVR_BR_CMP || pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z) {
                    uint32_t t_op_idx = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
                    uint32_t t_b = redir_blk(ctx, blk->insts.data[prev_idx].ops[t_op_idx].u.block_id);
                    if (t_b == next_b) {
                        invert_br = true;
                        inv_tgt_blk = f_b;
                        skip_last_jmp = true;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (skip_last_jmp && j == last_idx) continue;

            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &dloc, ins->loc_idx);

            /* Peephole: 32-bit ADD/SUB carry-chain fusion:
             *   i0: d_lo = add/sub(a_lo, b_lo)
             *   i1: h0   = add/sub(a_hi, b_hi)
             *   i2: d_hi = add_cy(h0, ca, cb)  (with d_hi == h0)
             * -> native add+adc / adc+adc or sub+sbc / sbc+sbc! */
            if ((ins->op == MI_AVR_ADD || ins->op == MI_AVR_SUB) && ins->width == 2u) {
                uint32_t k1 = j + 1u;
                while (k1 < n && (blk->insts.data[k1].op == MI_NOP || (skip_last_jmp && k1 == last_idx))) k1++;
                uint32_t k2 = (k1 < n) ? (k1 + 1u) : n;
                while (k2 < n && (blk->insts.data[k2].op == MI_NOP || (skip_last_jmp && k2 == last_idx))) k2++;
                if (k2 < n) {
                    const MInst *i1 = &blk->insts.data[k1];
                    const MInst *i2 = &blk->insts.data[k2];
                    if (ins->op == MI_AVR_ADD && i1->op == MI_AVR_ADD && i1->width == 2u &&
                        i2->op == MI_AVR_ADD_CY && !i2->is_signed) {
                        MPReg d_lo = ins->ops[0].u.preg, a_lo = ins->ops[1].u.preg, b_lo = ins->ops[2].u.preg;
                        MPReg h0   = i1->ops[0].u.preg,  a_hi = i1->ops[1].u.preg,  b_hi = i1->ops[2].u.preg;
                        MPReg d_hi = i2->ops[0].u.preg,  h0_2 = i2->ops[1].u.preg;
                        MPReg ca   = i2->ops[2].u.preg,  cb   = i2->ops[3].u.preg;
                        if (h0_2 == h0 && d_hi == h0 &&
                            ca == d_lo && (cb == a_lo || cb == b_lo) && cb != d_lo &&
                            h0 != ca && h0 != cb &&
                            d_lo != a_hi && d_lo != b_hi && d_hi != d_lo) {
                            MPReg rhs_lo = (d_lo == b_lo) ? a_lo : b_lo;
                            if (d_lo != a_lo && d_lo != b_lo) {
                                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d_lo), avr_lo_reg(a_lo));
                            }
                            fprintf(out, "\tadd r%u, r%u\n\tadc r%u, r%u\n",
                                    avr_lo_reg(d_lo), avr_lo_reg(rhs_lo),
                                    avr_hi_reg(d_lo), avr_hi_reg(rhs_lo));
                            MPReg rhs_hi = (d_hi == b_hi) ? a_hi : b_hi;
                            if (d_hi != a_hi && d_hi != b_hi) {
                                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d_hi), avr_lo_reg(a_hi));
                            }
                            fprintf(out, "\tadc r%u, r%u\n\tadc r%u, r%u\n",
                                    avr_lo_reg(d_hi), avr_lo_reg(rhs_hi),
                                    avr_hi_reg(d_hi), avr_hi_reg(rhs_hi));
                            j = k2;
                            continue;
                        }
                    } else if (ins->op == MI_AVR_SUB && i1->op == MI_AVR_SUB && i1->width == 2u &&
                               i2->op == MI_AVR_ADD_CY && i2->is_signed) {
                        MPReg d_lo = ins->ops[0].u.preg, a_lo = ins->ops[1].u.preg, b_lo = ins->ops[2].u.preg;
                        MPReg h0   = i1->ops[0].u.preg,  a_hi = i1->ops[1].u.preg,  b_hi = i1->ops[2].u.preg;
                        MPReg d_hi = i2->ops[0].u.preg,  h0_2 = i2->ops[1].u.preg;
                        MPReg ca   = i2->ops[2].u.preg,  cb   = i2->ops[3].u.preg;
                        if (h0_2 == h0 && d_hi == h0 &&
                            ca == a_lo && cb == b_lo && a_lo != b_lo &&
                            d_lo != a_lo && d_lo != b_lo &&
                            h0 != a_lo && h0 != b_lo &&
                            d_lo != a_hi && d_lo != b_hi && d_hi != d_lo &&
                            (d_hi != b_hi || d_hi == a_hi)) {
                            if (d_lo != a_lo) {
                                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d_lo), avr_lo_reg(a_lo));
                            }
                            fprintf(out, "\tsub r%u, r%u\n\tsbc r%u, r%u\n",
                                    avr_lo_reg(d_lo), avr_lo_reg(b_lo),
                                    avr_hi_reg(d_lo), avr_hi_reg(b_lo));
                            if (d_hi != a_hi) {
                                fprintf(out, "\tmovw r%u, r%u\n", avr_lo_reg(d_hi), avr_lo_reg(a_hi));
                            }
                            fprintf(out, "\tsbc r%u, r%u\n\tsbc r%u, r%u\n",
                                    avr_lo_reg(d_hi), avr_lo_reg(b_hi),
                                    avr_hi_reg(d_hi), avr_hi_reg(b_hi));
                            j = k2;
                            continue;
                        }
                    }
                }
            }

            if (invert_br && j == prev_idx) {
                if (ins->op == MI_AVR_BR_CMP) {
                    const char *bt = NULL, *bf = NULL;
                    MCond inv_cc = pir_asm_invert_cond(ins->ops[2].u.cond);
                    if (ins->ops[1].kind == MOP_IMM) {
                        emit_cmp_imm_and_cond(out, ins->ops[0].u.preg, MREG_NONE,
                                              (uint16_t)ins->ops[1].u.imm,
                                              ins->width, inv_cc, &bt, &bf);
                    } else {
                        emit_cmp_and_cond(out, ins->ops[0].u.preg, ins->ops[1].u.preg,
                                          ins->width, inv_cc, &bt, &bf);
                    }
                    avr_emit_cond_br(out, ctx, bt, bf, lp, mf->fn_index, inv_tgt_blk);
                    continue;
                }
                if (ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) {
                    MPReg r = ins->ops[0].u.preg;
                    if (ins->width == 1u) {
                        fprintf(out, "\ttst r%u\n", avr_lo_reg(r));
                    } else {
                        fprintf(out, "\tmov r0, r%u\n\tor r0, r%u\n", avr_lo_reg(r), avr_hi_reg(r));
                    }
                    const char *bt = (ins->op == MI_AVR_BR_NZ) ? "breq" : "brne";
                    const char *bf = (ins->op == MI_AVR_BR_NZ) ? "brne" : "breq";
                    avr_emit_cond_br(out, ctx, bt, bf, lp, mf->fn_index, inv_tgt_blk);
                    continue;
                }
            }

            emit_inst(ctx, mf, ins);
        }
    }

    /* Emit Flash jump tables (.short pm(target)) right after function in .text. */
    if (mf->jtables.len > 0u) {
        fputs("\t.p2align 1\n", out);
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            const MJTable *t = &mf->jtables.data[jt];
            fprintf(out, "%sJT%u_%u:\n", lp, mf->fn_index, jt);
            for (uint32_t k = 0u; k < t->num_entries; ++k) {
                fprintf(out, "\t.short pm(%sBB%u_%u)\n", lp, mf->fn_index, redir_blk(ctx, t->targets[k]));
            }
        }
    }

    ctx->blk_redir    = NULL;
    ctx->blk_word_off = NULL;
    ctx->use_rjmp     = false;
    free(blk_word_off);
    free(blk_redir);
    free(blk_skip);

    pir_asm_emit_func_epilogue(out, mod, target, mf, NULL);
    return true;
}

void pir_avr_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    AvrAsmCtx *ctx = (AvrAsmCtx *)calloc(1u, sizeof(AvrAsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, NULL, avr_emit_function);
    ctx->base.header_prefix = "; Generated by pirc (AVR ATmega1280)\n";
}
