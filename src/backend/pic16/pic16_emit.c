/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Microchip PIC16 Enhanced Mid-Range (PIC16F18855 / PIC16F1937, pic16-unknown-elf)
 * Unified Assembly (-S) & Direct ELF32 Binary (-c, EM_MCHP_PIC = 204, e_flags = 16) Emitter.
 *
 * Register file (Bank 0 with BSR=0 + Unbanked Common RAM + Core SFRs — zero MOVLB!):
 *   Core SFRs (0x00..0x0B): INDF0, INDF1, PCL, STATUS(Z,DC,C), FSR0L/H, FSR1L/H, BSR, WREG, PCLATH, INTCON
 *   Bank 0    (0x20..0x31): R0L/H..R7L/H (8 allocatable GP pairs), FPL/H (software FP)
 *   Common    (0x70..0x7F): T0L/H..T2L/H (3 caller-saved scratches), AT0..AT9 (emitter temps)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/pic18/pic_common.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* PIC16 ELF32 Relocation Types */
#define R_PIC16_CALL11 20u
#define R_PIC16_GOTO11 21u
#define R_PIC16_MOVLP  22u
#define R_PIC16_LO8    23u
#define R_PIC16_HI8    24u

/* Core SFR & Scratch File Register Addresses (7-bit) */
#define PIC16_SFR_INDF0  0x00u
#define PIC16_SFR_INDF1  0x01u
#define PIC16_SFR_PCL    0x02u
#define PIC16_SFR_STATUS 0x03u
#define PIC16_SFR_FSR0L  0x04u
#define PIC16_SFR_FSR0H  0x05u
#define PIC16_SFR_FSR1L  0x06u
#define PIC16_SFR_FSR1H  0x07u
#define PIC16_SFR_BSR    0x08u
#define PIC16_SFR_WREG   0x09u
#define PIC16_SFR_PCLATH 0x0Au
#define PIC16_SFR_INTCON 0x0Bu

#define PIC16_AT0 0x76u
#define PIC16_AT1 0x77u
#define PIC16_AT2 0x78u
#define PIC16_AT3 0x79u
#define PIC16_AT4 0x7Au
#define PIC16_AT5 0x7Bu

#define PIC16_W 0u
#define PIC16_F 1u

#define PIC16_FSR0 0u
#define PIC16_FSR1 1u

#define PIC16_IND_PREINC  0u
#define PIC16_IND_PREDEC  1u
#define PIC16_IND_POSTINC 2u
#define PIC16_IND_POSTDEC 3u

/* 14-Bit Instruction Encoding Macros (DS40001802 Table 36-3) */
#define PIC16_OP_RESET           0x0001u
#define PIC16_OP_RETURN          0x0008u
#define PIC16_OP_CALLW           0x000Au
#define PIC16_OP_BRW             0x000Bu
#define PIC16_OP_MOVIW_M(n, mm)  ((uint16_t)(0x0010u | (((uint16_t)(n) & 1u) << 2u) | ((uint16_t)(mm) & 3u)))
#define PIC16_OP_MOVWI_M(n, mm)  ((uint16_t)(0x0018u | (((uint16_t)(n) & 1u) << 2u) | ((uint16_t)(mm) & 3u)))
#define PIC16_OP_MOVWF(f)        ((uint16_t)(0x0080u | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_CLRF(f)         ((uint16_t)(0x0180u | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_FD(base, f, d)  ((uint16_t)((base) | (((uint16_t)(d) & 1u) << 7u) | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_BIT(base, f, b) ((uint16_t)((base) | (((uint16_t)(b) & 7u) << 7u) | ((uint16_t)(f) & 0x7Fu)))
#define PIC16_OP_CALL(k11)       ((uint16_t)(0x2000u | ((uint16_t)(k11) & 0x7FFu)))
#define PIC16_OP_GOTO(k11)       ((uint16_t)(0x2800u | ((uint16_t)(k11) & 0x7FFu)))
#define PIC16_OP_MOVLW(k8)       ((uint16_t)(0x3000u | ((uint16_t)(k8) & 0xFFu)))
#define PIC16_OP_ADDFSR(n, k6)   ((uint16_t)(0x3100u | (((uint16_t)(n) & 1u) << 6u) | ((uint16_t)(k6) & 0x3Fu)))
#define PIC16_OP_MOVLP(k7)       ((uint16_t)(0x3180u | ((uint16_t)(k7) & 0x7Fu)))
#define PIC16_OP_BRA(k9)         ((uint16_t)(0x3200u | ((uint16_t)(k9) & 0x1FFu)))
#define PIC16_OP_MOVIW_K(n, k6)  ((uint16_t)(0x3F00u | (((uint16_t)(n) & 1u) << 6u) | ((uint16_t)(k6) & 0x3Fu)))
#define PIC16_OP_MOVWI_K(n, k6)  ((uint16_t)(0x3F80u | (((uint16_t)(n) & 1u) << 6u) | ((uint16_t)(k6) & 0x3Fu)))

typedef enum {
    PIC16_FIX_BRA9_LOC = 0,
    PIC16_FIX_BRA9_BLK,
    PIC16_FIX_LONG_JMP_BLK,
} Pic16FixKind;

typedef struct {
    Pic16FixKind kind;
    uint64_t     pos;
    uint32_t     target;
} Pic16Fixup;

typedef struct {
    bool     is_blk;
    uint32_t id;
} Pic16Tgt;

typedef struct {
    PirAsmBaseCtx        base; /* MUST be first: pir_backend_emit_asm casts em.ctx to PirAsmBaseCtx* */
    FILE                *out;
    PirObj              *obj;
    const PirTargetSpec *target;

    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    bool            use_bra;
    bool            emit_err;
    PicFsr0State    fsr0;

    uint32_t        local_seq;
    uint64_t       *local_off;
    uint32_t        local_cap;

    Pic16Fixup     *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;
} Pic16Ctx;

static bool pic16_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    static const char *const RESERVED[] = {
        "W", "F", "WREG", "STATUS", "BSR", "PCL", "PCLATH", "INTCON",
        "FSR0L", "FSR0H", "INDF0", "FSR1L", "FSR1H", "INDF1", "FSR0", "FSR1",
        "R0L", "R0H", "R1L", "R1H", "R2L", "R2H", "R3L", "R3H",
        "R4L", "R4H", "R5L", "R5H", "R6L", "R6H", "R7L", "R7H",
        "FPL", "FPH", "T0L", "T0H", "T1L", "T1H", "T2L", "T2H",
        "AT0", "AT1", "AT2", "AT3", "AT4", "AT5", "AT6", "AT7", "AT8", "AT9"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static uint8_t rlo(MPReg r) {
    static const uint8_t A[16] = {
        0x20u, 0x22u, 0x24u, 0x26u, 0x28u, 0x2Au, 0x2Cu, 0x2Eu,
        0x70u, 0x72u, 0x74u, 0x30u, PIC16_SFR_FSR1L, 0x20u, 0x20u, 0x20u
    };
    return A[(uint32_t)r & 15u];
}

static uint8_t rhi(MPReg r) {
    static const uint8_t A[16] = {
        0x21u, 0x23u, 0x25u, 0x27u, 0x29u, 0x2Bu, 0x2Du, 0x2Fu,
        0x71u, 0x73u, 0x75u, 0x31u, PIC16_SFR_FSR1H, 0x21u, 0x21u, 0x21u
    };
    return A[(uint32_t)r & 15u];
}

static const char *freg_name(uint8_t f) {
    static const char *const SFR[12] = {
        "INDF0", "INDF1", "PCL", "STATUS", "FSR0L", "FSR0H",
        "FSR1L", "FSR1H", "BSR", "WREG", "PCLATH", "INTCON"
    };
    static const char *const B0[18] = {
        "R0L", "R0H", "R1L", "R1H", "R2L", "R2H", "R3L", "R3H",
        "R4L", "R4H", "R5L", "R5H", "R6L", "R6H", "R7L", "R7H", "FPL", "FPH"
    };
    static const char *const COM[12] = {
        "T0L", "T0H", "T1L", "T1H", "T2L", "T2H",
        "AT0", "AT1", "AT2", "AT3", "AT4", "AT5"
    };
    if (f < 12u)              return SFR[f];
    if (f >= 0x20u && f <= 0x31u) return B0[f - 0x20u];
    if (f >= 0x70u && f <= 0x7Bu) return COM[f - 0x70u];
    return "WREG";
}

static uint32_t redir_blk(const Pic16Ctx *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static uint64_t cur_pos(const Pic16Ctx *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

static void emit14(Pic16Ctx *c, uint16_t word) {
    if (c->obj) pir_obj_emit_u16_le(c->obj, c->cur_sec, (uint16_t)(word & 0x3FFFu));
}

static uint32_t new_local(Pic16Ctx *c) {
    uint32_t id = c->local_seq++;
    if (c->obj && id >= c->local_cap) {
        uint32_t nc = c->local_cap ? c->local_cap * 2u : 64u;
        while (nc <= id) nc *= 2u;
        uint64_t *nl = (uint64_t *)realloc(c->local_off, (size_t)nc * sizeof(uint64_t));
        if (!nl) abort();
        for (uint32_t i = c->local_cap; i < nc; ++i) nl[i] = UINT64_MAX;
        c->local_off = nl;
        c->local_cap = nc;
    }
    if (c->obj) c->local_off[id] = UINT64_MAX;
    return id;
}

static void def_local(Pic16Ctx *c, uint32_t id) {
    if (c->out) fprintf(c->out, "%sl_%u:\n", pir_asm_lbl_pfx(c->target), id);
    else c->local_off[id] = cur_pos(c);
}

static void add_fixup(Pic16Ctx *c, Pic16FixKind kind, uint64_t pos, uint32_t target) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        c->fixups = (Pic16Fixup *)realloc(c->fixups, (size_t)nc * sizeof(Pic16Fixup));
        if (!c->fixups) abort();
        c->fix_cap = nc;
    }
    c->fixups[c->fix_len].kind   = kind;
    c->fixups[c->fix_len].pos    = pos;
    c->fixups[c->fix_len].target = target;
    c->fix_len++;
}

static bool patch_bra(Pic16Ctx *c, uint64_t br_pos, uint64_t dst_pos) {
    int64_t diff_bytes = (int64_t)dst_pos - (int64_t)(br_pos + 2u);
    if ((diff_bytes & 1) != 0) return false;
    int64_t disp = diff_bytes / 2;
    if (disp < -256 || disp > 255) return false;
    pir_obj_patch_u16_le(c->obj, c->cur_sec, br_pos, PIC16_OP_BRA((uint32_t)(int32_t)disp));
    return true;
}

/* =========================================================================
 * Low-Level Dual ASM / 14-Bit Binary Instruction Primitives
 * ========================================================================= */

static void op_imp(Pic16Ctx *c, const char *mn, uint16_t word) {
    if (c->out) fprintf(c->out, "\t%s\n", mn);
    else emit14(c, word);
}

static void op_f(Pic16Ctx *c, const char *mn, uint16_t word, uint8_t f) {
    if (c->out) fprintf(c->out, "\t%s %s\n", mn, freg_name(f));
    else emit14(c, word);
}

static void op_fd(Pic16Ctx *c, const char *mn, uint16_t base, uint8_t f, uint8_t d) {
    if (c->out) fprintf(c->out, "\t%s %s, %c\n", mn, freg_name(f), d ? 'F' : 'W');
    else emit14(c, PIC16_OP_FD(base, f, d));
}

static void op_fb(Pic16Ctx *c, const char *mn, uint16_t base, uint8_t f, uint8_t b) {
    if (c->out) fprintf(c->out, "\t%s %s, %u\n", mn, freg_name(f), (unsigned)b);
    else emit14(c, PIC16_OP_BIT(base, f, b));
}

static void op_lit(Pic16Ctx *c, const char *mn, uint16_t base, uint8_t k) {
    if (c->out) fprintf(c->out, "\t%s %u\n", mn, (unsigned)k);
    else emit14(c, (uint16_t)(base | (uint16_t)k));
}

static void op_addfsr(Pic16Ctx *c, uint8_t fsr, int32_t k6) {
    if (c->out) fprintf(c->out, "\tADDFSR %u, %d\n", (unsigned)fsr, (int)k6);
    else emit14(c, PIC16_OP_ADDFSR(fsr, (uint32_t)k6));
}

static void op_moviw_off(Pic16Ctx *c, uint8_t fsr, int32_t k6) {
    if (c->out) fprintf(c->out, "\tMOVIW %d[FSR%u]\n", (int)k6, (unsigned)fsr);
    else emit14(c, PIC16_OP_MOVIW_K(fsr, (uint32_t)k6));
}

static void op_movwi_off(Pic16Ctx *c, uint8_t fsr, int32_t k6) {
    if (c->out) fprintf(c->out, "\tMOVWI %d[FSR%u]\n", (int)k6, (unsigned)fsr);
    else emit14(c, PIC16_OP_MOVWI_K(fsr, (uint32_t)k6));
}

static void op_movind_m(Pic16Ctx *c, bool is_read, uint8_t fsr, uint8_t mm) {
    if (c->out) {
        static const char *const FMT[4] = { "++FSR%u", "--FSR%u", "FSR%u++", "FSR%u--" };
        fprintf(c->out, "\t%s ", is_read ? "MOVIW" : "MOVWI");
        fprintf(c->out, FMT[mm & 3u], (unsigned)fsr);
        fputc('\n', c->out);
    } else {
        emit14(c, is_read ? PIC16_OP_MOVIW_M(fsr, mm) : PIC16_OP_MOVWI_M(fsr, mm));
    }
}

#define p16_movwf(c, f)       op_f((c), "MOVWF", PIC16_OP_MOVWF(f), (f))
#define p16_clrf(c, f)        op_f((c), "CLRF",  PIC16_OP_CLRF(f),  (f))
#define p16_movf(c, f, d)     op_fd((c), "MOVF",   0x0800u, (f), (d))
#define p16_addwf(c, f, d)    op_fd((c), "ADDWF",  0x0700u, (f), (d))
#define p16_addwfc(c, f, d)   op_fd((c), "ADDWFC", 0x3D00u, (f), (d))
#define p16_subwf(c, f, d)    op_fd((c), "SUBWF",  0x0200u, (f), (d))
#define p16_subwfb(c, f, d)   op_fd((c), "SUBWFB", 0x3B00u, (f), (d))
#define p16_andwf(c, f, d)    op_fd((c), "ANDWF",  0x0500u, (f), (d))
#define p16_iorwf(c, f, d)    op_fd((c), "IORWF",  0x0400u, (f), (d))
#define p16_xorwf(c, f, d)    op_fd((c), "XORWF",  0x0600u, (f), (d))
#define p16_comf(c, f, d)     op_fd((c), "COMF",   0x0900u, (f), (d))
#define p16_incf(c, f, d)     op_fd((c), "INCF",   0x0A00u, (f), (d))
#define p16_decf(c, f, d)     op_fd((c), "DECF",   0x0300u, (f), (d))
#define p16_decfsz(c, f, d)   op_fd((c), "DECFSZ", 0x0B00u, (f), (d))
#define p16_swapf(c, f, d)    op_fd((c), "SWAPF",  0x0E00u, (f), (d))
#define p16_lslf(c, f, d)     op_fd((c), "LSLF",   0x3500u, (f), (d))
#define p16_lsrf(c, f, d)     op_fd((c), "LSRF",   0x3600u, (f), (d))
#define p16_asrf(c, f, d)     op_fd((c), "ASRF",   0x3700u, (f), (d))
#define p16_rlf(c, f, d)      op_fd((c), "RLF",    0x0D00u, (f), (d))
#define p16_rrf(c, f, d)      op_fd((c), "RRF",    0x0C00u, (f), (d))
#define p16_bcf(c, f, b)      op_fb((c), "BCF",    0x1000u, (f), (b))
#define p16_bsf(c, f, b)      op_fb((c), "BSF",    0x1400u, (f), (b))
#define p16_btfsc(c, f, b)    op_fb((c), "BTFSC",  0x1800u, (f), (b))
#define p16_btfss(c, f, b)    op_fb((c), "BTFSS",  0x1C00u, (f), (b))
#define p16_movlw(c, k)       op_lit((c), "MOVLW", 0x3000u, (k))
#define p16_andlw(c, k)       op_lit((c), "ANDLW", 0x3900u, (k))
#define p16_xorlw(c, k)       op_lit((c), "XORLW", 0x3A00u, (k))

static void emit_bra_loc(Pic16Ctx *c, uint32_t lid) {
    if (c->out) {
        fprintf(c->out, "\tBRA %sl_%u\n", pir_asm_lbl_pfx(c->target), lid);
    } else {
        uint64_t p = cur_pos(c);
        emit14(c, PIC16_OP_BRA(0u));
        add_fixup(c, PIC16_FIX_BRA9_LOC, p, lid);
    }
}

static void emit_tgt_bra(Pic16Ctx *c, Pic16Tgt tgt) {
    if (!tgt.is_blk) {
        emit_bra_loc(c, tgt.id);
        return;
    }
    if (c->out) {
        fprintf(c->out, "\tBRA %sF%u_B%u\n", pir_asm_lbl_pfx(c->target), c->cur_fn_idx, tgt.id);
    } else {
        uint64_t p = cur_pos(c);
        emit14(c, PIC16_OP_BRA(0u));
        add_fixup(c, PIC16_FIX_BRA9_BLK, p, tgt.id);
    }
}

static void emit_tgt_long_jmp(Pic16Ctx *c, Pic16Tgt tgt) {
    if (!tgt.is_blk) {
        emit_bra_loc(c, tgt.id);
        return;
    }
    if (c->out) {
        const char *lp = pir_asm_lbl_pfx(c->target);
        fprintf(c->out, "\tMOVLP hi(%sF%u_B%u)\n\tGOTO %sF%u_B%u\n",
                lp, c->cur_fn_idx, tgt.id, lp, c->cur_fn_idx, tgt.id);
    } else {
        uint64_t p = cur_pos(c);
        emit14(c, PIC16_OP_MOVLP(0u));
        emit14(c, PIC16_OP_GOTO(0u));
        add_fixup(c, PIC16_FIX_LONG_JMP_BLK, p, tgt.id);
    }
}

static void emit_tgt_jmp(Pic16Ctx *c, Pic16Tgt tgt, bool use_bra) {
    if (!tgt.is_blk || use_bra) emit_tgt_bra(c, tgt);
    else                        emit_tgt_long_jmp(c, tgt);
}

static void emit_skip_jmp(Pic16Ctx *c, uint8_t f, uint8_t b, bool jump_if_set,
                          Pic16Tgt tgt, bool use_bra) {
    if (!tgt.is_blk || use_bra) {
        if (jump_if_set) p16_btfsc(c, f, b);
        else             p16_btfss(c, f, b);
        emit_tgt_bra(c, tgt);
    } else {
        uint32_t sk = new_local(c);
        if (jump_if_set) p16_btfss(c, f, b);
        else             p16_btfsc(c, f, b);
        emit_bra_loc(c, sk);
        emit_tgt_long_jmp(c, tgt);
        def_local(c, sk);
    }
}

/* =========================================================================
 * Code Generation Helpers
 * ========================================================================= */

static void emit_irq_save_disable(Pic16Ctx *c) {
    p16_movf(c, PIC16_SFR_INTCON, PIC16_W);
    p16_movwf(c, PIC16_AT5);
    p16_bcf(c, PIC16_SFR_INTCON, 7u);
}

static void emit_irq_restore(Pic16Ctx *c) {
    p16_btfsc(c, PIC16_AT5, 7u);
    p16_bsf(c, PIC16_SFR_INTCON, 7u);
}

static void emit_mov_pair(Pic16Ctx *c, MPReg d, MPReg s, uint8_t w) {
    if (d == s) return;
    p16_movf(c, rlo(s), PIC16_W);
    p16_movwf(c, rlo(d));
    if (w >= 2u) {
        p16_movf(c, rhi(s), PIC16_W);
        p16_movwf(c, rhi(d));
    }
}

static void emit_li_byte(Pic16Ctx *c, uint8_t dst, uint8_t v) {
    if (v == 0u) {
        p16_clrf(c, dst);
    } else {
        p16_movlw(c, v);
        p16_movwf(c, dst);
    }
}

static void emit_li_pair(Pic16Ctx *c, MPReg d, uint16_t v, uint8_t w) {
    uint8_t lo = (uint8_t)(v & 0xFFu);
    uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
    emit_li_byte(c, rlo(d), lo);
    if (w >= 2u) {
        if (hi == lo && lo != 0u) p16_movwf(c, rhi(d));
        else                      emit_li_byte(c, rhi(d), hi);
    }
}

static void emit_adj_fsr1(Pic16Ctx *c, int16_t delta) {
    if (delta == 0) return;
    if (delta >= -32 && delta <= 31) {
        op_addfsr(c, PIC16_FSR1, (int32_t)delta);
        return;
    }
    if (delta >= -64 && delta <= 62) {
        int16_t half = (delta > 0) ? 31 : -32;
        op_addfsr(c, PIC16_FSR1, (int32_t)half);
        op_addfsr(c, PIC16_FSR1, (int32_t)(delta - half));
        return;
    }
    uint16_t k = (uint16_t)delta;
    p16_movlw(c, (uint8_t)(k & 0xFFu));
    p16_addwf(c, PIC16_SFR_FSR1L, PIC16_F);
    p16_movlw(c, (uint8_t)((k >> 8u) & 0xFFu));
    p16_addwfc(c, PIC16_SFR_FSR1H, PIC16_F);
}

static void emit_addi(Pic16Ctx *c, MPReg d, MPReg s, uint16_t k, uint8_t w) {
    if (d == PIC_SP && s == PIC_SP && w == 2u) {
        emit_adj_fsr1(c, (int16_t)k);
        return;
    }
    uint8_t lo = (uint8_t)(k & 0xFFu);
    uint8_t hi = (uint8_t)((k >> 8u) & 0xFFu);
    if (w == 1u) {
        if (lo == 0u) {
            emit_mov_pair(c, d, s, 1u);
        } else if (lo == 1u) {
            if (d == s) p16_incf(c, rlo(d), PIC16_F);
            else { p16_incf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); }
        } else if (lo == 0xFFu) {
            if (d == s) p16_decf(c, rlo(d), PIC16_F);
            else { p16_decf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); }
        } else {
            p16_movlw(c, lo);
            if (d == s) p16_addwf(c, rlo(d), PIC16_F);
            else { p16_addwf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); }
        }
        return;
    }
    if (k == 0u) { emit_mov_pair(c, d, s, 2u); return; }
    if (k == 1u && d == s) {
        p16_incf(c, rlo(d), PIC16_F);
        p16_btfsc(c, PIC16_SFR_STATUS, 2u);
        p16_incf(c, rhi(d), PIC16_F);
        return;
    }
    if (k == 0xFFFFu && d == s) {
        p16_movlw(c, 1u);
        p16_subwf(c, rlo(d), PIC16_F);
        p16_btfss(c, PIC16_SFR_STATUS, 0u);
        p16_decf(c, rhi(d), PIC16_F);
        return;
    }
    if (lo == 0u) {
        if (d != s) { p16_movf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); }
        if (hi == 1u) {
            if (d == s) p16_incf(c, rhi(d), PIC16_F);
            else { p16_incf(c, rhi(s), PIC16_W); p16_movwf(c, rhi(d)); }
        } else if (hi == 0xFFu) {
            if (d == s) p16_decf(c, rhi(d), PIC16_F);
            else { p16_decf(c, rhi(s), PIC16_W); p16_movwf(c, rhi(d)); }
        } else {
            p16_movlw(c, hi);
            if (d == s) p16_addwf(c, rhi(d), PIC16_F);
            else { p16_addwf(c, rhi(s), PIC16_W); p16_movwf(c, rhi(d)); }
        }
        return;
    }
    p16_movlw(c, lo);
    if (d == s) {
        p16_addwf(c, rlo(d), PIC16_F);
        p16_movlw(c, hi);
        p16_addwfc(c, rhi(d), PIC16_F);
    } else {
        p16_addwf(c, rlo(s), PIC16_W);
        p16_movwf(c, rlo(d));
        p16_movlw(c, hi);
        p16_addwfc(c, rhi(s), PIC16_W);
        p16_movwf(c, rhi(d));
    }
}

static void emit_load_fsr0(Pic16Ctx *c, MPReg base, int16_t disp) {
    if (c->fsr0.valid && c->fsr0.base == base) {
        int32_t delta = (int32_t)disp - (int32_t)c->fsr0.disp;
        if (delta == 0) return;
        if (delta >= -32 && delta <= 31) {
            op_addfsr(c, PIC16_FSR0, delta);
            c->fsr0.disp = disp;
            return;
        }
    }
    uint16_t d = (uint16_t)disp;
    if (d == 0u) {
        p16_movf(c, rlo(base), PIC16_W);
        p16_movwf(c, PIC16_SFR_FSR0L);
        p16_movf(c, rhi(base), PIC16_W);
        p16_movwf(c, PIC16_SFR_FSR0H);
    } else {
        uint8_t lo = (uint8_t)(d & 0xFFu);
        uint8_t hi = (uint8_t)((d >> 8u) & 0xFFu);
        if (lo == 0u) {
            p16_movf(c, rlo(base), PIC16_W);
            p16_movwf(c, PIC16_SFR_FSR0L);
            p16_movlw(c, hi);
            p16_addwf(c, rhi(base), PIC16_W);
            p16_movwf(c, PIC16_SFR_FSR0H);
        } else {
            p16_movlw(c, lo);
            p16_addwf(c, rlo(base), PIC16_W);
            p16_movwf(c, PIC16_SFR_FSR0L);
            p16_movlw(c, hi);
            p16_addwfc(c, rhi(base), PIC16_W);
            p16_movwf(c, PIC16_SFR_FSR0H);
        }
    }
    c->fsr0.valid = true;
    c->fsr0.base  = base;
    c->fsr0.disp  = disp;
}

static void emit_load(Pic16Ctx *c, MPReg dst, MPReg base, int16_t disp, uint8_t w) {
    int32_t lim = (w == 1u) ? 31 : 30;
    if (base == PIC_SP && disp >= -32 && disp <= lim) {
        op_moviw_off(c, PIC16_FSR1, (int32_t)disp);
        p16_movwf(c, rlo(dst));
        if (w >= 2u) { op_moviw_off(c, PIC16_FSR1, (int32_t)disp + 1); p16_movwf(c, rhi(dst)); }
        pic_fsr0_invalidate_reg(&c->fsr0, dst);
        return;
    }
    if (c->fsr0.valid && c->fsr0.base == base) {
        int32_t rel = (int32_t)disp - (int32_t)c->fsr0.disp;
        if (rel >= -32 && rel <= lim) {
            op_moviw_off(c, PIC16_FSR0, rel);
            p16_movwf(c, rlo(dst));
            if (w >= 2u) { op_moviw_off(c, PIC16_FSR0, rel + 1); p16_movwf(c, rhi(dst)); }
            pic_fsr0_invalidate_reg(&c->fsr0, dst);
            return;
        }
    }
    if (disp >= -32 && disp <= lim) {
        emit_load_fsr0(c, base, 0);
        op_moviw_off(c, PIC16_FSR0, (int32_t)disp);
        p16_movwf(c, rlo(dst));
        if (w >= 2u) { op_moviw_off(c, PIC16_FSR0, (int32_t)disp + 1); p16_movwf(c, rhi(dst)); }
        pic_fsr0_invalidate_reg(&c->fsr0, dst);
        return;
    }
    emit_load_fsr0(c, base, disp);
    if (w == 1u) {
        p16_movf(c, PIC16_SFR_INDF0, PIC16_W);
        p16_movwf(c, rlo(dst));
    } else {
        op_movind_m(c, true, PIC16_FSR0, PIC16_IND_POSTINC);
        p16_movwf(c, rlo(dst));
        p16_movf(c, PIC16_SFR_INDF0, PIC16_W);
        p16_movwf(c, rhi(dst));
        c->fsr0.disp = (int16_t)(c->fsr0.disp + 1);
    }
    pic_fsr0_invalidate_reg(&c->fsr0, dst);
}

static void emit_store(Pic16Ctx *c, MPReg src, MPReg base, int16_t disp, uint8_t w) {
    int32_t lim = (w == 1u) ? 31 : 30;
    if (base == PIC_SP && disp >= -32 && disp <= lim) {
        p16_movf(c, rlo(src), PIC16_W);
        op_movwi_off(c, PIC16_FSR1, (int32_t)disp);
        if (w >= 2u) { p16_movf(c, rhi(src), PIC16_W); op_movwi_off(c, PIC16_FSR1, (int32_t)disp + 1); }
        return;
    }
    if (c->fsr0.valid && c->fsr0.base == base) {
        int32_t rel = (int32_t)disp - (int32_t)c->fsr0.disp;
        if (rel >= -32 && rel <= lim) {
            p16_movf(c, rlo(src), PIC16_W);
            op_movwi_off(c, PIC16_FSR0, rel);
            if (w >= 2u) { p16_movf(c, rhi(src), PIC16_W); op_movwi_off(c, PIC16_FSR0, rel + 1); }
            return;
        }
    }
    if (disp >= -32 && disp <= lim) {
        emit_load_fsr0(c, base, 0);
        p16_movf(c, rlo(src), PIC16_W);
        op_movwi_off(c, PIC16_FSR0, (int32_t)disp);
        if (w >= 2u) { p16_movf(c, rhi(src), PIC16_W); op_movwi_off(c, PIC16_FSR0, (int32_t)disp + 1); }
        return;
    }
    emit_load_fsr0(c, base, disp);
    if (w == 1u) {
        p16_movf(c, rlo(src), PIC16_W);
        p16_movwf(c, PIC16_SFR_INDF0);
    } else {
        p16_movf(c, rlo(src), PIC16_W);
        op_movind_m(c, false, PIC16_FSR0, PIC16_IND_POSTINC);
        p16_movf(c, rhi(src), PIC16_W);
        p16_movwf(c, PIC16_SFR_INDF0);
        c->fsr0.disp = (int16_t)(c->fsr0.disp + 1);
    }
}

static void emit_br_cmp(Pic16Ctx *c, MPReg lhs, const MOperand *rhs_op,
                        MCond cc, uint8_t w, Pic16Tgt tgt, bool use_bra) {
    bool is_imm  = (rhs_op->kind == MOP_IMM);
    uint16_t imm = 0u;
    MPReg rhs    = is_imm ? PIC_R0 : rhs_op->u.preg;

    if (is_imm) {
        PirCmpImmKind ck = pir_asm_norm_cmp_imm16(cc, w, (uint16_t)rhs_op->u.imm, &cc, &imm);
        if (ck == PIR_CMP_ALWAYS_FALSE) return;
        if (ck == PIR_CMP_ALWAYS_TRUE)  { emit_tgt_jmp(c, tgt, use_bra); return; }
    } else if (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS) {
        MPReg t = lhs; lhs = rhs; rhs = t;
        cc = pir_cond_swap(cc);
    }

    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        uint8_t msb = (w == 1u) ? rlo(lhs) : rhi(lhs);
        emit_skip_jmp(c, msb, 7u, cc == MCOND_LT, tgt, use_bra);
        return;
    }
    if (is_imm && imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
        if (w == 1u) p16_movf(c, rlo(lhs), PIC16_F);
        else { p16_movf(c, rlo(lhs), PIC16_W); p16_iorwf(c, rhi(lhs), PIC16_W); }
        emit_skip_jmp(c, PIC16_SFR_STATUS, 2u, cc == MCOND_EQ, tgt, use_bra);
        return;
    }

    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (w == 1u) {
            if (is_imm) p16_movlw(c, (uint8_t)(imm & 0xFFu));
            else        p16_movf(c, rlo(rhs), PIC16_W);
            p16_xorwf(c, rlo(lhs), PIC16_W);
            emit_skip_jmp(c, PIC16_SFR_STATUS, 2u, cc == MCOND_EQ, tgt, use_bra);
            return;
        }
        if (cc == MCOND_NE) {
            if (is_imm) p16_movlw(c, (uint8_t)(imm & 0xFFu));
            else        p16_movf(c, rlo(rhs), PIC16_W);
            p16_xorwf(c, rlo(lhs), PIC16_W);
            emit_skip_jmp(c, PIC16_SFR_STATUS, 2u, false, tgt, use_bra);
            if (is_imm) p16_movlw(c, (uint8_t)((imm >> 8u) & 0xFFu));
            else        p16_movf(c, rhi(rhs), PIC16_W);
            p16_xorwf(c, rhi(lhs), PIC16_W);
            emit_skip_jmp(c, PIC16_SFR_STATUS, 2u, false, tgt, use_bra);
        } else {
            uint32_t sk = new_local(c);
            if (is_imm) p16_movlw(c, (uint8_t)(imm & 0xFFu));
            else        p16_movf(c, rlo(rhs), PIC16_W);
            p16_xorwf(c, rlo(lhs), PIC16_W);
            p16_btfss(c, PIC16_SFR_STATUS, 2u);
            emit_bra_loc(c, sk);
            if (is_imm) p16_movlw(c, (uint8_t)((imm >> 8u) & 0xFFu));
            else        p16_movf(c, rhi(rhs), PIC16_W);
            p16_xorwf(c, rhi(lhs), PIC16_W);
            emit_skip_jmp(c, PIC16_SFR_STATUS, 2u, true, tgt, use_bra);
            def_local(c, sk);
        }
        return;
    }

    if (cc == MCOND_CC || cc == MCOND_CS) {
        if (is_imm) p16_movlw(c, (uint8_t)(imm & 0xFFu));
        else        p16_movf(c, rlo(rhs), PIC16_W);
        p16_subwf(c, rlo(lhs), PIC16_W);
        if (w >= 2u) {
            if (is_imm) p16_movlw(c, (uint8_t)((imm >> 8u) & 0xFFu));
            else        p16_movf(c, rhi(rhs), PIC16_W);
            p16_subwfb(c, rhi(lhs), PIC16_W);
        }
        emit_skip_jmp(c, PIC16_SFR_STATUS, 0u, cc == MCOND_CS, tgt, use_bra);
        return;
    }

    if (w == 1u) {
        p16_movf(c, rlo(lhs), PIC16_W);
        p16_xorlw(c, 128u);
        p16_movwf(c, PIC16_AT1);
        if (is_imm) p16_movlw(c, (uint8_t)((imm & 0xFFu) ^ 0x80u));
        else { p16_movf(c, rlo(rhs), PIC16_W); p16_xorlw(c, 128u); }
        p16_subwf(c, PIC16_AT1, PIC16_W);
    } else {
        if (is_imm) p16_movlw(c, (uint8_t)(imm & 0xFFu));
        else        p16_movf(c, rlo(rhs), PIC16_W);
        p16_subwf(c, rlo(lhs), PIC16_W);
        p16_movf(c, rhi(lhs), PIC16_W);
        p16_xorlw(c, 128u);
        p16_movwf(c, PIC16_AT1);
        if (is_imm) p16_movlw(c, (uint8_t)(((imm >> 8u) & 0xFFu) ^ 0x80u));
        else { p16_movf(c, rhi(rhs), PIC16_W); p16_xorlw(c, 128u); }
        p16_subwfb(c, PIC16_AT1, PIC16_W);
    }
    emit_skip_jmp(c, PIC16_SFR_STATUS, 0u, cc == MCOND_GE, tgt, use_bra);
}

static void emit_shli(Pic16Ctx *c, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(c, d, s, 1u); return; }
        if (sh >= 4u) {
            p16_swapf(c, rlo(s), PIC16_W); p16_andlw(c, 240u); p16_movwf(c, rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) p16_lslf(c, rlo(d), PIC16_F);
            return;
        }
        if (sh == 1u && d != s) { p16_lslf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); return; }
        emit_mov_pair(c, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) p16_lslf(c, rlo(d), PIC16_F);
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(c, d, s, 2u); return; }
    if (sh >= 12u) {
        p16_swapf(c, rlo(s), PIC16_W); p16_andlw(c, 240u); p16_movwf(c, rhi(d)); p16_clrf(c, rlo(d));
        for (uint32_t i = 12u; i < sh; ++i) p16_lslf(c, rhi(d), PIC16_F);
        return;
    }
    if (sh >= 8u) {
        p16_movf(c, rlo(s), PIC16_W); p16_movwf(c, rhi(d)); p16_clrf(c, rlo(d));
        for (uint32_t i = 8u; i < sh; ++i) p16_lslf(c, rhi(d), PIC16_F);
        return;
    }
    emit_mov_pair(c, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) { p16_lslf(c, rlo(d), PIC16_F); p16_rlf(c, rhi(d), PIC16_F); }
}

static void emit_shri(Pic16Ctx *c, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(c, d, s, 1u); return; }
        if (sh >= 4u) {
            p16_swapf(c, rlo(s), PIC16_W); p16_andlw(c, 15u); p16_movwf(c, rlo(d));
            for (uint32_t i = 4u; i < sh; ++i) p16_lsrf(c, rlo(d), PIC16_F);
            return;
        }
        if (sh == 1u && d != s) { p16_lsrf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); return; }
        emit_mov_pair(c, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) p16_lsrf(c, rlo(d), PIC16_F);
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(c, d, s, 2u); return; }
    if (sh >= 12u) {
        p16_swapf(c, rhi(s), PIC16_W); p16_andlw(c, 15u); p16_movwf(c, rlo(d)); p16_clrf(c, rhi(d));
        for (uint32_t i = 12u; i < sh; ++i) p16_lsrf(c, rlo(d), PIC16_F);
        return;
    }
    if (sh >= 8u) {
        p16_movf(c, rhi(s), PIC16_W); p16_movwf(c, rlo(d)); p16_clrf(c, rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) p16_lsrf(c, rlo(d), PIC16_F);
        return;
    }
    emit_mov_pair(c, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) { p16_lsrf(c, rhi(d), PIC16_F); p16_rrf(c, rlo(d), PIC16_F); }
}

static void emit_sari(Pic16Ctx *c, MPReg d, MPReg s, uint32_t sh, uint8_t w) {
    if (w == 1u) {
        sh &= 7u;
        if (sh == 0u) { emit_mov_pair(c, d, s, 1u); return; }
        if (sh == 1u && d != s) { p16_asrf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); return; }
        emit_mov_pair(c, d, s, 1u);
        for (uint32_t i = 0u; i < sh; ++i) p16_asrf(c, rlo(d), PIC16_F);
        return;
    }
    sh &= 15u;
    if (sh == 0u) { emit_mov_pair(c, d, s, 2u); return; }
    if (sh == 15u) {
        p16_movlw(c, 0u); p16_btfsc(c, rhi(s), 7u); p16_movlw(c, 255u);
        p16_movwf(c, rlo(d)); p16_movwf(c, rhi(d));
        return;
    }
    if (sh >= 8u) {
        p16_movf(c, rhi(s), PIC16_W); p16_movwf(c, rlo(d));
        p16_movlw(c, 0u); p16_btfsc(c, rlo(d), 7u); p16_movlw(c, 255u);
        p16_movwf(c, rhi(d));
        for (uint32_t i = 8u; i < sh; ++i) p16_asrf(c, rlo(d), PIC16_F);
        return;
    }
    emit_mov_pair(c, d, s, 2u);
    for (uint32_t i = 0u; i < sh; ++i) { p16_asrf(c, rhi(d), PIC16_F); p16_rrf(c, rlo(d), PIC16_F); }
}

static void emit_var_shift(Pic16Ctx *c, MOpcode op, MPReg d, MPReg a, MPReg cnt, uint8_t w) {
    uint8_t mask = (w == 1u) ? 7u : 15u;
    p16_movf(c, rlo(cnt), PIC16_W);
    p16_andlw(c, mask);
    p16_movwf(c, PIC16_AT0);
    emit_mov_pair(c, d, a, w);
    if (w >= 2u && (op == MI_AVR_SHL || op == MI_AVR_SHR)) {
        uint32_t no8 = new_local(c);
        p16_btfss(c, PIC16_AT0, 3u);
        emit_bra_loc(c, no8);
        if (op == MI_AVR_SHL) {
            p16_movf(c, rlo(d), PIC16_W); p16_movwf(c, rhi(d)); p16_clrf(c, rlo(d));
        } else {
            p16_movf(c, rhi(d), PIC16_W); p16_movwf(c, rlo(d)); p16_clrf(c, rhi(d));
        }
        p16_bcf(c, PIC16_AT0, 3u);
        def_local(c, no8);
    }
    uint32_t done = new_local(c), loop = new_local(c);
    p16_movf(c, PIC16_AT0, PIC16_F);
    p16_btfsc(c, PIC16_SFR_STATUS, 2u);
    emit_bra_loc(c, done);
    def_local(c, loop);
    if (op == MI_AVR_SHL) {
        p16_lslf(c, rlo(d), PIC16_F);
        if (w >= 2u) p16_rlf(c, rhi(d), PIC16_F);
    } else if (op == MI_AVR_SHR) {
        if (w >= 2u) { p16_lsrf(c, rhi(d), PIC16_F); p16_rrf(c, rlo(d), PIC16_F); }
        else         { p16_lsrf(c, rlo(d), PIC16_F); }
    } else {
        if (w >= 2u) { p16_asrf(c, rhi(d), PIC16_F); p16_rrf(c, rlo(d), PIC16_F); }
        else         { p16_asrf(c, rlo(d), PIC16_F); }
    }
    p16_decfsz(c, PIC16_AT0, PIC16_F);
    emit_bra_loc(c, loop);
    def_local(c, done);
}

static void emit_bit_imm_byte(Pic16Ctx *c, MOpcode op, uint8_t df, uint8_t sf, uint8_t k) {
    const char *mn = (op == MI_AVR_ANDI) ? "ANDWF" : (op == MI_AVR_ORI) ? "IORWF" : "XORWF";
    uint16_t base  = (op == MI_AVR_ANDI) ? 0x0500u : (op == MI_AVR_ORI) ? 0x0400u : 0x0600u;
    if (op == MI_AVR_ANDI && k == 0u) {
        p16_clrf(c, df);
    } else if ((op == MI_AVR_ANDI && k == 0xFFu) ||
               (op == MI_AVR_ORI  && k == 0u) ||
               (op == MI_AVR_XORI && k == 0u)) {
        if (df != sf) { p16_movf(c, sf, PIC16_W); p16_movwf(c, df); }
    } else if (op == MI_AVR_ORI && k == 0xFFu) {
        p16_movlw(c, 255u); p16_movwf(c, df);
    } else if (op == MI_AVR_XORI && k == 0xFFu) {
        if (df == sf) p16_comf(c, df, PIC16_F);
        else { p16_comf(c, sf, PIC16_W); p16_movwf(c, df); }
    } else {
        p16_movlw(c, k);
        if (df == sf) op_fd(c, mn, base, df, PIC16_F);
        else { op_fd(c, mn, base, sf, PIC16_W); p16_movwf(c, df); }
    }
}

static void pic16_emit_inst(Pic16Ctx *c, const MFunc *mf, const MInst *ins) {
    uint8_t w = (ins->width == 1u) ? 1u : 2u;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI:
            emit_li_pair(c, ins->ops[0].u.preg, (uint16_t)ins->ops[1].u.imm, w);
            return;

        case MI_AVR_MOV:
        case MI_COPY:
            emit_mov_pair(c, ins->ops[0].u.preg, ins->ops[1].u.preg, w);
            return;

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off       = ins->ops[1].u.sym.offset;
            if (c->out) {
                for (uint32_t hi = 0u; hi < 2u; ++hi) {
                    fprintf(c->out, "\tMOVLW %s(", hi ? "hi" : "lo");
                    pir_asm_emit_sym(c->out, c->target, sname, NULL, pic16_needs_sym_quote);
                    if (off > 0)      fprintf(c->out, " + %" PRId64, off);
                    else if (off < 0) fprintf(c->out, " - %" PRIu64, (uint64_t)0u - (uint64_t)off);
                    fprintf(c->out, ")\n\tMOVWF %s\n", freg_name(hi ? rhi(d) : rlo(d)));
                }
            } else {
                uint32_t sym = pir_obj_find_or_add_sym(c->obj, sname, false);
                uint64_t p0 = cur_pos(c);
                emit14(c, PIC16_OP_MOVLW(0u));
                pir_obj_add_elf_reloc(c->obj, c->cur_sec, p0, sym, R_PIC16_LO8, off);
                emit14(c, PIC16_OP_MOVWF(rlo(d)));
                uint64_t p1 = cur_pos(c);
                emit14(c, PIC16_OP_MOVLW(0u));
                pir_obj_add_elf_reloc(c->obj, c->cur_sec, p1, sym, R_PIC16_HI8, off);
                emit14(c, PIC16_OP_MOVWF(rhi(d)));
            }
            return;
        }

        case MI_AVR_LD:
            emit_load(c, ins->ops[0].u.preg, ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_ST:
            emit_store(c, ins->ops[0].u.preg, ins->ops[1].u.preg, (int16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            p16_movf(c, rhi(r), PIC16_W);
            op_movind_m(c, false, PIC16_FSR1, PIC16_IND_PREDEC);
            p16_movf(c, rlo(r), PIC16_W);
            op_movind_m(c, false, PIC16_FSR1, PIC16_IND_PREDEC);
            return;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            op_movind_m(c, true, PIC16_FSR1, PIC16_IND_POSTINC);
            p16_movwf(c, rlo(r));
            op_movind_m(c, true, PIC16_FSR1, PIC16_IND_POSTINC);
            p16_movwf(c, rhi(r));
            return;
        }

        case MI_AVR_IN_SP:
            emit_mov_pair(c, ins->ops[0].u.preg, PIC_SP, 2u);
            return;

        case MI_AVR_OUT_SP:
            emit_mov_pair(c, PIC_SP, ins->ops[0].u.preg, 2u);
            return;

        case MI_AVR_ADJ_SP:
            emit_adj_fsr1(c, (int16_t)ins->ops[0].u.imm);
            return;

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a || d == b) {
                MPReg other = (d == a) ? b : a;
                p16_movf(c, rlo(other), PIC16_W); p16_addwf(c, rlo(d), PIC16_F);
                if (w >= 2u) { p16_movf(c, rhi(other), PIC16_W); p16_addwfc(c, rhi(d), PIC16_F); }
            } else {
                p16_movf(c, rlo(b), PIC16_W); p16_addwf(c, rlo(a), PIC16_W); p16_movwf(c, rlo(d));
                if (w >= 2u) { p16_movf(c, rhi(b), PIC16_W); p16_addwfc(c, rhi(a), PIC16_W); p16_movwf(c, rhi(d)); }
            }
            return;
        }

        case MI_AVR_ADDI:
            emit_addi(c, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint16_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == a) {
                p16_movf(c, rlo(b), PIC16_W); p16_subwf(c, rlo(d), PIC16_F);
                if (w >= 2u) { p16_movf(c, rhi(b), PIC16_W); p16_subwfb(c, rhi(d), PIC16_F); }
            } else {
                p16_movf(c, rlo(b), PIC16_W); p16_subwf(c, rlo(a), PIC16_W); p16_movwf(c, rlo(d));
                if (w >= 2u) { p16_movf(c, rhi(b), PIC16_W); p16_subwfb(c, rhi(a), PIC16_W); p16_movwf(c, rhi(d)); }
            }
            return;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            const char *mn = (ins->op == MI_AVR_AND) ? "ANDWF" : (ins->op == MI_AVR_OR) ? "IORWF" : "XORWF";
            uint16_t base  = (ins->op == MI_AVR_AND) ? 0x0500u : (ins->op == MI_AVR_OR) ? 0x0400u : 0x0600u;
            if (d == a || d == b) {
                MPReg other = (d == a) ? b : a;
                p16_movf(c, rlo(other), PIC16_W); op_fd(c, mn, base, rlo(d), PIC16_F);
                if (w >= 2u) { p16_movf(c, rhi(other), PIC16_W); op_fd(c, mn, base, rhi(d), PIC16_F); }
            } else {
                p16_movf(c, rlo(b), PIC16_W); op_fd(c, mn, base, rlo(a), PIC16_W); p16_movwf(c, rlo(d));
                if (w >= 2u) { p16_movf(c, rhi(b), PIC16_W); op_fd(c, mn, base, rhi(a), PIC16_W); p16_movwf(c, rhi(d)); }
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint16_t k = (uint16_t)ins->ops[2].u.imm;
            emit_bit_imm_byte(c, ins->op, rlo(d), rlo(s), (uint8_t)(k & 0xFFu));
            if (w >= 2u) emit_bit_imm_byte(c, ins->op, rhi(d), rhi(s), (uint8_t)((k >> 8u) & 0xFFu));
            return;
        }

        case MI_AVR_SHLI:
            emit_shli(c, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SHRI:
            emit_shri(c, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SARI:
            emit_sari(c, ins->ops[0].u.preg, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm, w);
            return;

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
            emit_var_shift(c, ins->op, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg, w);
            return;

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) { p16_movf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); }
            p16_clrf(c, rhi(d));
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) { p16_movf(c, rlo(s), PIC16_W); p16_movwf(c, rlo(d)); }
            p16_movlw(c, 0u); p16_btfsc(c, rlo(d), 7u); p16_movlw(c, 255u); p16_movwf(c, rhi(d));
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg;
            MCond cc = ins->ops[3].u.cond;
            bool disjoint = (d != lhs) && (ins->ops[2].kind == MOP_IMM || d != ins->ops[2].u.preg);
            if (disjoint) {
                uint32_t e_lbl = new_local(c);
                Pic16Tgt e_tgt = { false, e_lbl };
                p16_clrf(c, rlo(d)); p16_clrf(c, rhi(d));
                emit_br_cmp(c, lhs, &ins->ops[2], pir_asm_invert_cond(cc), w, e_tgt, true);
                p16_incf(c, rlo(d), PIC16_F);
                def_local(c, e_lbl);
            } else {
                uint32_t t_lbl = new_local(c), e_lbl = new_local(c);
                Pic16Tgt t_tgt = { false, t_lbl };
                emit_br_cmp(c, lhs, &ins->ops[2], cc, w, t_tgt, true);
                p16_clrf(c, rlo(d)); p16_clrf(c, rhi(d));
                emit_bra_loc(c, e_lbl);
                def_local(c, t_lbl);
                p16_movlw(c, 1u); p16_movwf(c, rlo(d)); p16_clrf(c, rhi(d));
                def_local(c, e_lbl);
            }
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (tv == fv) { emit_mov_pair(c, d, tv, w); return; }
            if (d == fv || d == tv) {
                uint32_t e_lbl = new_local(c);
                p16_movf(c, rlo(cond), PIC16_F);
                if (d == fv) p16_btfsc(c, PIC16_SFR_STATUS, 2u);
                else         p16_btfss(c, PIC16_SFR_STATUS, 2u);
                emit_bra_loc(c, e_lbl);
                emit_mov_pair(c, d, (d == fv) ? tv : fv, w);
                def_local(c, e_lbl);
                return;
            }
            uint32_t f_lbl = new_local(c), e_lbl = new_local(c);
            p16_movf(c, rlo(cond), PIC16_F);
            p16_btfsc(c, PIC16_SFR_STATUS, 2u);
            emit_bra_loc(c, f_lbl);
            emit_mov_pair(c, d, tv, w);
            emit_bra_loc(c, e_lbl);
            def_local(c, f_lbl);
            emit_mov_pair(c, d, fv, w);
            def_local(c, e_lbl);
            return;
        }

        case MI_AVR_ATOMIC_LD:
            emit_irq_save_disable(c);
            emit_load(c, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w);
            emit_irq_restore(c);
            return;

        case MI_AVR_ATOMIC_ST:
            emit_irq_save_disable(c);
            emit_store(c, ins->ops[0].u.preg, ins->ops[1].u.preg, 0, w);
            emit_irq_restore(c);
            return;

        case MI_AVR_ATOMIC_RMW: {
            pic_fsr0_invalidate_all(&c->fsr0);
            emit_irq_save_disable(c);
            MPReg d = ins->ops[0].u.preg, ptr = ins->ops[1].u.preg, val = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            emit_load_fsr0(c, ptr, 0);
            if (w == 1u) {
                p16_movf(c, PIC16_SFR_INDF0, PIC16_W); p16_movwf(c, PIC16_AT0);
            } else {
                op_movind_m(c, true, PIC16_FSR0, PIC16_IND_POSTINC); p16_movwf(c, PIC16_AT0);
                p16_movf(c, PIC16_SFR_INDF0, PIC16_W); p16_movwf(c, PIC16_AT1);
            }
            switch (rop) {
                case PIR_RMW_XCHG:
                    p16_movf(c, rlo(val), PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_movwf(c, PIC16_AT3); }
                    break;
                case PIR_RMW_ADD:
                    p16_movf(c, rlo(val), PIC16_W); p16_addwf(c, PIC16_AT0, PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_addwfc(c, PIC16_AT1, PIC16_W); p16_movwf(c, PIC16_AT3); }
                    break;
                case PIR_RMW_SUB:
                    p16_movf(c, rlo(val), PIC16_W); p16_subwf(c, PIC16_AT0, PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_subwfb(c, PIC16_AT1, PIC16_W); p16_movwf(c, PIC16_AT3); }
                    break;
                case PIR_RMW_AND:
                    p16_movf(c, rlo(val), PIC16_W); p16_andwf(c, PIC16_AT0, PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_andwf(c, PIC16_AT1, PIC16_W); p16_movwf(c, PIC16_AT3); }
                    break;
                case PIR_RMW_OR:
                    p16_movf(c, rlo(val), PIC16_W); p16_iorwf(c, PIC16_AT0, PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_iorwf(c, PIC16_AT1, PIC16_W); p16_movwf(c, PIC16_AT3); }
                    break;
                case PIR_RMW_XOR:
                    p16_movf(c, rlo(val), PIC16_W); p16_xorwf(c, PIC16_AT0, PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_xorwf(c, PIC16_AT1, PIC16_W); p16_movwf(c, PIC16_AT3); }
                    break;
                case PIR_RMW_NAND:
                    p16_movf(c, rlo(val), PIC16_W); p16_andwf(c, PIC16_AT0, PIC16_W);
                    p16_movwf(c, PIC16_AT2); p16_comf(c, PIC16_AT2, PIC16_F);
                    if (w >= 2u) {
                        p16_movf(c, rhi(val), PIC16_W); p16_andwf(c, PIC16_AT1, PIC16_W);
                        p16_movwf(c, PIC16_AT3); p16_comf(c, PIC16_AT3, PIC16_F);
                    }
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    bool is_s   = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MAX_S);
                    bool is_min = (rop == PIR_RMW_MIN_S || rop == PIR_RMW_MIN_U);
                    uint32_t take_val = new_local(c), done_mm = new_local(c);
                    if (is_s) {
                        if (w == 1u) {
                            p16_movf(c, PIC16_AT0, PIC16_W); p16_xorlw(c, 128u); p16_movwf(c, PIC16_AT4);
                            p16_movf(c, rlo(val), PIC16_W); p16_xorlw(c, 128u); p16_subwf(c, PIC16_AT4, PIC16_W);
                        } else {
                            p16_movf(c, rlo(val), PIC16_W); p16_subwf(c, PIC16_AT0, PIC16_W);
                            p16_movf(c, PIC16_AT1, PIC16_W); p16_xorlw(c, 128u); p16_movwf(c, PIC16_AT4);
                            p16_movf(c, rhi(val), PIC16_W); p16_xorlw(c, 128u); p16_subwfb(c, PIC16_AT4, PIC16_W);
                        }
                    } else {
                        p16_movf(c, rlo(val), PIC16_W); p16_subwf(c, PIC16_AT0, PIC16_W);
                        if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_subwfb(c, PIC16_AT1, PIC16_W); }
                    }
                    if (is_min) p16_btfsc(c, PIC16_SFR_STATUS, 0u);
                    else        p16_btfss(c, PIC16_SFR_STATUS, 0u);
                    emit_bra_loc(c, take_val);
                    p16_movf(c, PIC16_AT0, PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, PIC16_AT1, PIC16_W); p16_movwf(c, PIC16_AT3); }
                    emit_bra_loc(c, done_mm);
                    def_local(c, take_val);
                    p16_movf(c, rlo(val), PIC16_W); p16_movwf(c, PIC16_AT2);
                    if (w >= 2u) { p16_movf(c, rhi(val), PIC16_W); p16_movwf(c, PIC16_AT3); }
                    def_local(c, done_mm);
                    break;
                }
            }
            pic_fsr0_invalidate_all(&c->fsr0);
            emit_load_fsr0(c, ptr, 0);
            if (w == 1u) {
                p16_movf(c, PIC16_AT2, PIC16_W); p16_movwf(c, PIC16_SFR_INDF0);
                p16_movf(c, PIC16_AT0, PIC16_W); p16_movwf(c, rlo(d));
            } else {
                p16_movf(c, PIC16_AT2, PIC16_W); op_movind_m(c, false, PIC16_FSR0, PIC16_IND_POSTINC);
                p16_movf(c, PIC16_AT3, PIC16_W); p16_movwf(c, PIC16_SFR_INDF0);
                p16_movf(c, PIC16_AT0, PIC16_W); p16_movwf(c, rlo(d));
                p16_movf(c, PIC16_AT1, PIC16_W); p16_movwf(c, rhi(d));
            }
            pic_fsr0_invalidate_all(&c->fsr0);
            emit_irq_restore(c);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            pic_fsr0_invalidate_all(&c->fsr0);
            emit_irq_save_disable(c);
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg ptr = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t neq = new_local(c), end = new_local(c);
            emit_load_fsr0(c, ptr, 0);
            if (w == 1u) {
                p16_movf(c, PIC16_SFR_INDF0, PIC16_W); p16_movwf(c, rlo(d_old)); p16_clrf(c, rhi(d_old));
                p16_movf(c, rlo(exp), PIC16_W); p16_xorwf(c, rlo(d_old), PIC16_W);
                p16_btfss(c, PIC16_SFR_STATUS, 2u); emit_bra_loc(c, neq);
                p16_movf(c, rlo(des), PIC16_W); p16_movwf(c, PIC16_SFR_INDF0);
            } else {
                op_movind_m(c, true, PIC16_FSR0, PIC16_IND_POSTINC); p16_movwf(c, rlo(d_old));
                p16_movf(c, PIC16_SFR_INDF0, PIC16_W); p16_movwf(c, rhi(d_old));
                p16_movf(c, rlo(exp), PIC16_W); p16_xorwf(c, rlo(d_old), PIC16_W);
                p16_btfss(c, PIC16_SFR_STATUS, 2u); emit_bra_loc(c, neq);
                p16_movf(c, rhi(exp), PIC16_W); p16_xorwf(c, rhi(d_old), PIC16_W);
                p16_btfss(c, PIC16_SFR_STATUS, 2u); emit_bra_loc(c, neq);
                pic_fsr0_invalidate_all(&c->fsr0);
                emit_load_fsr0(c, ptr, 0);
                p16_movf(c, rlo(des), PIC16_W); op_movind_m(c, false, PIC16_FSR0, PIC16_IND_POSTINC);
                p16_movf(c, rhi(des), PIC16_W); p16_movwf(c, PIC16_SFR_INDF0);
            }
            p16_movlw(c, 1u); p16_movwf(c, rlo(d_ok)); p16_clrf(c, rhi(d_ok));
            emit_bra_loc(c, end);
            def_local(c, neq);
            p16_clrf(c, rlo(d_ok)); p16_clrf(c, rhi(d_ok));
            def_local(c, end);
            emit_irq_restore(c);
            pic_fsr0_invalidate_all(&c->fsr0);
            return;
        }

        case MI_AVR_JMP: {
            Pic16Tgt tgt = { true, redir_blk(c, ins->ops[0].u.block_id) };
            emit_tgt_jmp(c, tgt, c->use_bra);
            return;
        }

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            Pic16Tgt tgt = { true, redir_blk(c, ins->ops[1].u.block_id) };
            if (w == 1u) p16_movf(c, rlo(r), PIC16_F);
            else { p16_movf(c, rlo(r), PIC16_W); p16_iorwf(c, rhi(r), PIC16_W); }
            emit_skip_jmp(c, PIC16_SFR_STATUS, 2u, ins->op == MI_AVR_BR_Z, tgt, c->use_bra);
            return;
        }

        case MI_AVR_BR_CMP: {
            Pic16Tgt tgt = { true, redir_blk(c, ins->ops[3].u.block_id) };
            emit_br_cmp(c, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.cond, w, tgt, c->use_bra);
            return;
        }

        case MI_AVR_CALL: {
            const char *sname = ins->ops[0].u.sym.name;
            if (c->out) {
                fputs("\tMOVLP hi(", c->out);
                pir_asm_emit_sym(c->out, c->target, sname, NULL, pic16_needs_sym_quote);
                fputs(")\n\tCALL ", c->out);
                pir_asm_emit_sym(c->out, c->target, sname, NULL, pic16_needs_sym_quote);
                fputc('\n', c->out);
            } else {
                uint32_t sym = pir_obj_find_or_add_sym(c->obj, sname, false);
                uint64_t pos = cur_pos(c);
                emit14(c, PIC16_OP_MOVLP(0u));
                emit14(c, PIC16_OP_CALL(0u));
                pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos, sym, R_PIC16_MOVLP, 0);
                pir_obj_add_elf_reloc(c->obj, c->cur_sec, pos + 2u, sym, R_PIC16_CALL11, 0);
            }
            return;
        }

        case MI_AVR_ICALL: {
            MPReg fn = ins->ops[0].u.preg;
            if (c->out) {
                p16_movf(c, rhi(fn), PIC16_W);
                p16_movwf(c, PIC16_SFR_PCLATH);
                p16_movf(c, rlo(fn), PIC16_W);
            } else {
                /* ELF .text symbols are byte-addressed (2 * word_addr); shift right by 1. */
                p16_lsrf(c, rhi(fn), PIC16_W);
                p16_movwf(c, PIC16_SFR_PCLATH);
                p16_rrf(c, rlo(fn), PIC16_W);
            }
            op_imp(c, "CALLW", PIC16_OP_CALLW);
            return;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx     = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            Pic16Tgt def_tgt = { true, redir_blk(c, jt->default_blk) };
            p16_movlw(c, (uint8_t)(jt->num_entries & 0xFFu));
            p16_subwf(c, rlo(idx), PIC16_W);
            p16_movlw(c, (uint8_t)((jt->num_entries >> 8u) & 0xFFu));
            p16_subwfb(c, rhi(idx), PIC16_W);
            emit_skip_jmp(c, PIC16_SFR_STATUS, 0u, true, def_tgt, c->use_bra);
            if (c->use_bra) {
                p16_movf(c, rlo(idx), PIC16_W);
                op_imp(c, "BRW", PIC16_OP_BRW);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    Pic16Tgt ct = { true, redir_blk(c, jt->targets[k]) };
                    emit_tgt_bra(c, ct);
                }
            } else if (jt->num_entries <= 128u) {
                p16_lslf(c, rlo(idx), PIC16_W);
                op_imp(c, "BRW", PIC16_OP_BRW);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    Pic16Tgt ct = { true, redir_blk(c, jt->targets[k]) };
                    emit_tgt_long_jmp(c, ct);
                }
            } else {
                c->emit_err = true;
            }
            return;
        }

        case MI_AVR_RET:
            op_imp(c, "RETURN", PIC16_OP_RETURN);
            return;

        case MI_AVR_TRAP:
            op_imp(c, "TRAP", PIC16_OP_RESET);
            return;

        default:
            op_imp(c, "TRAP", PIC16_OP_RESET);
            c->emit_err = true;
            return;
    }
}

/* =========================================================================
 * CodeEmitter Vtable (Unified Text Assembly & Direct ELF32 Binary)
 * ========================================================================= */

static bool pic16_emit_blocks_pass(Pic16Ctx *c, const MFunc *mf,
                                   const bool *blk_skip, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    const char *lp = c->out ? pir_asm_lbl_pfx(c->target) : NULL;

    for (uint32_t b = 0u; b < nb && !c->emit_err; ++b) {
        if (blk_skip[b]) continue;
        if (actual_blk_off) actual_blk_off[b] = cur_pos(c);
        if (c->out && b > 0u) fprintf(c->out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        pic_fsr0_invalidate_all(&c->fsr0);

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip[next_b]) next_b++;
        PirAsmTailPlan tail = pir_asm_plan_block_tail(blk, c->blk_redir, next_b, nb);

        for (uint32_t j = 0u; j < blk->insts.len && !c->emit_err; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (tail.skip_last_jmp && j == tail.last_idx) continue;
            if (tail.invert_br && j == tail.prev_idx) {
                MInst inv = *ins;
                if (ins->op == MI_AVR_BR_CMP) {
                    inv.ops[2].u.cond     = pir_asm_invert_cond(ins->ops[2].u.cond);
                    inv.ops[3].u.block_id = tail.inv_tgt_blk;
                } else {
                    inv.op                = (ins->op == MI_AVR_BR_NZ) ? MI_AVR_BR_Z : MI_AVR_BR_NZ;
                    inv.ops[1].u.block_id = tail.inv_tgt_blk;
                }
                pic16_emit_inst(c, mf, &inv);
                pic_fsr0_invalidate_all(&c->fsr0);
                continue;
            }
#ifdef PIR_VERIFY_ALL
            uint64_t enc_p0 = cur_pos(c);
#endif
            pic16_emit_inst(c, mf, ins);
#ifdef PIR_VERIFY_ALL
            if (c->obj && !c->emit_err) {
                uint64_t enc_words = (cur_pos(c) - enc_p0) / 2u;
                uint32_t est_words = pic16_est_inst_words(mf, ins);
                if (enc_words > (uint64_t)est_words) {
                    fprintf(stderr, "INTERNAL ERROR: pic16_est_inst_words undercount: op=%u actual=%llu est=%u\n",
                            (unsigned)ins->op, (unsigned long long)enc_words, (unsigned)est_words);
                    abort();
                }
            }
#endif
            pic_fsr0_post_inst(&c->fsr0, ins);
        }
    }
    return !c->emit_err;
}

static bool pic16_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Pic16Ctx *c = (Pic16Ctx *)em->ctx;
    if (c->out) {
        fputs("; Generated by pirc for Microchip PIC16 Enhanced Mid-Range (pic16-unknown-elf)\n\t.text\n\n",
              c->out);
    } else {
        (void)pir_obj_get_section(c->obj, PIR_SEC_TEXT, NULL);
    }
    return true;
}

static bool pic16_emit_func(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Pic16Ctx *c           = (Pic16Ctx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb           = mf->blocks.len;

    c->cur_fn_idx = mf->fn_index;

    uint32_t *redir    = NULL;
    bool     *blk_skip = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &redir, &blk_skip);
    c->blk_redir = redir;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += pic16_est_inst_words(mf, &blk->insts.data[j]);
        }
    }

    bool ok = true;
    if (c->out) {
        pir_asm_emit_func_prologue(c->out, mod, c->target, mf, 0u, "@", pic16_needs_sym_quote);
        c->use_bra  = (total_words <= 220u);
        c->emit_err = false;
        ok = pic16_emit_blocks_pass(c, mf, blk_skip, NULL);
        pir_asm_emit_func_epilogue(c->out, mod, c->target, mf, pic16_needs_sym_quote);
    } else {
        c->cur_sec = pir_obj_begin_func_section(c->obj, fn, false, 2u);
        uint64_t fn_start         = cur_pos(c);
        uint32_t fn_sym           = pir_obj_define_sym(c->obj, fn->name, false, c->cur_sec,
                                                       fn_start, 0u,
                                                       pir_obj_bind_from_linkage(fn->linkage),
                                                       PIR_SYM_FUNC);
        uint32_t sec_start_relocs = c->obj->secs[c->cur_sec].reloc_len;
        uint64_t *actual_blk_off  = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
        if (!actual_blk_off) abort();

        uint32_t start_rlvl = (total_words <= 220u) ? 0u : 1u;
        ok = false;
        for (uint32_t rlvl = start_rlvl; rlvl < 2u; ++rlvl) {
            c->obj->secs[c->cur_sec].len       = fn_start;
            c->obj->secs[c->cur_sec].reloc_len = sec_start_relocs;
            c->fix_len    = 0u;
            c->local_seq  = 0u;
            c->emit_err   = false;
            c->use_bra    = (rlvl == 0u);
            pic_fsr0_invalidate_all(&c->fsr0);
            memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

            if (!pic16_emit_blocks_pass(c, mf, blk_skip, actual_blk_off)) {
                ok = false;
                break;
            }

            bool bra_fail    = false;
            bool need_anchor = false;
            for (uint32_t fi = 0u; fi < c->fix_len; ++fi) {
                const Pic16Fixup *fx = &c->fixups[fi];
                if (fx->kind == PIC16_FIX_BRA9_LOC || fx->kind == PIC16_FIX_BRA9_BLK) {
                    uint64_t dst = (fx->kind == PIC16_FIX_BRA9_LOC)
                                   ? c->local_off[fx->target]
                                   : actual_blk_off[fx->target];
                    if (!patch_bra(c, fx->pos, dst)) bra_fail = true;
                } else {
                    need_anchor = true;
                }
            }
            if (bra_fail) continue;

            if (need_anchor) {
                char aname[64];
                snprintf(aname, sizeof(aname), ".Lfn%u", c->cur_fn_idx);
                uint32_t fn_base_sym = pir_obj_define_sym(c->obj, aname, true, c->cur_sec,
                                                          fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
                for (uint32_t fi = 0u; fi < c->fix_len; ++fi) {
                    const Pic16Fixup *fx = &c->fixups[fi];
                    if (fx->kind == PIC16_FIX_LONG_JMP_BLK) {
                        int64_t add = (int64_t)(actual_blk_off[fx->target] - fn_start);
                        pir_obj_add_elf_reloc(c->obj, c->cur_sec, fx->pos,
                                              fn_base_sym, R_PIC16_MOVLP, add);
                        pir_obj_add_elf_reloc(c->obj, c->cur_sec, fx->pos + 2u,
                                              fn_base_sym, R_PIC16_GOTO11, add);
                    }
                }
            }

            ok = true;
            break;
        }
        pir_obj_set_sym_size(c->obj, fn_sym, cur_pos(c) - fn_start);
        free(actual_blk_off);
    }

    c->blk_redir = NULL;
    free(blk_skip);
    free(redir);
    return ok;
}

static bool pic16_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Pic16Ctx *c = (Pic16Ctx *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, pic16_needs_sym_quote);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static bool pic16_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Pic16Ctx *c = (Pic16Ctx *)em->ctx;
    free(c->local_off);
    free(c->fixups);
    c->local_off = NULL;
    c->fixups    = NULL;
    return true;
}

static void pic16_emitter_init_common(PirCodeEmitter *em, FILE *out, PirObj *obj,
                                      const PirTargetSpec *target) {
    Pic16Ctx *c = (Pic16Ctx *)calloc(1u, sizeof(Pic16Ctx));
    if (!c) abort();
    c->out                 = out;
    c->obj                 = obj;
    c->target              = target;
    em->ctx                = c;
    em->emit_module_header = pic16_emit_header;
    em->emit_function      = pic16_emit_func;
    em->emit_globals       = pic16_emit_globals;
    em->emit_module_footer = pic16_emit_footer;
}

void pir_pic16_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    pic16_emitter_init_common(em, out, NULL, target);
}

void pir_pic16_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    pic16_emitter_init_common(em, NULL, obj, target);
}
