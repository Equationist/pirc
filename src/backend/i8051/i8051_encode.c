/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Intel 8051 / MCS-51 (i8051-unknown-elf) Direct ELF32 Little-Endian
 * Machine-Code Binary Encoder.
 *
 * Consumes MIR produced by pir_i8051_isel_func + pir_regalloc_run +
 * pir_i8051_frame_lower and emits exact MCS-51 1/2/3-byte machine code
 * directly into PirObj (ELF32 LE, EM_8051=165, SHT_RELA).
 *
 * Register / IRAM ABI (100% parity with i8051_asm.c):
 *   - r0..r3  = Bank 0 R0:R1..R6:R7 (IRAM 0x00..0x07, caller-saved args/rets)
 *   - r4..r9  = IRAM 0x20..0x2B (callee-saved, bit-addressable)
 *   - r10     = IRAM 0x2C..0x2D (caller-saved, bit-addressable)
 *   - r11     = IRAM 0x2E..0x2F (SCRATCH_GP0, caller-saved, bit-addressable)
 *   - r12     = IRAM 0x08..0x09 (SCRATCH_GP1, caller-saved)
 *   - r13     = IRAM 0x0A..0x0B (SCRATCH_GP2, callee-saved)
 *   - SPX     = IRAM 0x0C..0x0D (16-bit XDATA stack pointer)
 *   - FPX     = IRAM 0x0E..0x0F (16-bit XDATA frame pointer)
 *   - T0..T7  = IRAM 0x10..0x17 (emitter internal byte temporaries)
 *
 * MCS-51 ELF32 SHT_RELA relocation types:
 *   - PIR_REL_ABS16 (R_8051_16): 16-bit LE address in .data/.rodata
 *   - R_8051_16_BE = 10: 16-bit BE address at inst_pos + 1 for LCALL (0x12),
 *                        LJMP (0x02), and MOV DPTR, #sym+off (0x90)
 *   - R_8051_LO8   = 11: 8-bit low byte at immediate byte position (lo8(sym+off))
 *   - R_8051_HI8   = 12: 8-bit high byte at immediate byte position (hi8(sym+off))
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* MCS-51 ELF32 SHT_RELA raw relocation types */
#define R_8051_16     1u
#define R_8051_16_BE  10u
#define R_8051_LO8    11u
#define R_8051_HI8    12u

/* Emitter internal scratch IRAM byte addresses (0x10..0x17) */
#define I8051_T0 0x10u
#define I8051_T1 0x11u
#define I8051_T2 0x12u
#define I8051_T3 0x13u
#define I8051_T4 0x14u
#define I8051_T5 0x15u
#define I8051_T6 0x16u
#define I8051_T7 0x17u

/* Hardware SFR direct addresses */
#define I8051_SFR_SP   0x81u
#define I8051_SFR_DPL  0x82u
#define I8051_SFR_DPH  0x83u
#define I8051_SFR_IE   0xA8u
#define I8051_SFR_PSW  0xD0u
#define I8051_SFR_ACC  0xE0u
#define I8051_SFR_B    0xF0u

/* Hardware bit addresses */
#define I8051_BIT_EA   0xAFu /* IE.7  */
#define I8051_BIT_OV   0xD2u /* PSW.2 */
#define I8051_BIT_ACC7 0xE7u /* ACC.7 */

/* MCS-51 ALU A base opcodes: +0=#imm, +1=direct, +2/@Ri, +4/Rn */
#define MCS51_ALU_ADD  0x24u
#define MCS51_ALU_ADDC 0x34u
#define MCS51_ALU_ORL  0x44u
#define MCS51_ALU_ANL  0x54u
#define MCS51_ALU_XRL  0x64u
#define MCS51_ALU_SUBB 0x94u

/* MCS-51 short branch opcodes */
#define MCS51_OP_JB    0x20u
#define MCS51_OP_JNB   0x30u
#define MCS51_OP_JC    0x40u
#define MCS51_OP_JNC   0x50u
#define MCS51_OP_JZ    0x60u
#define MCS51_OP_JNZ   0x70u
#define MCS51_OP_SJMP  0x80u

typedef enum {
    DPTR_UNKNOWN = 0,
    DPTR_REG_DISP,
    DPTR_SYM_OFF
} I8051DptrKind;

typedef enum {
    I8051_FIX_REL8_BLK = 0, /* 8-bit signed PC-relative offset byte to target_b */
    I8051_FIX_ABS16_BE_BLK, /* 16-bit BE R_8051_16_BE -> .Lfn<idx> + (blk_off[target_b] - fn_start) */
    I8051_FIX_ABS16_BE_OFF  /* 16-bit BE R_8051_16_BE -> .Lfn<idx> + addend */
} I8051FixKind;

typedef struct {
    I8051FixKind kind;
    uint64_t     pos;      /* byte offset of the rel8 byte or 16-bit BE operand in cur_sec */
    uint32_t     target_b; /* redirected block ID (for *_BLK fixups) */
    int64_t      addend;   /* offset from fn_start (for I8051_FIX_ABS16_BE_OFF) */
} I8051Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint64_t             fn_start;
    const uint32_t      *blk_redir;
    const uint32_t      *blk_est_off;
    uint32_t             cur_blk;
    bool                 force_long_br;
    bool                 encode_err;

    /* Per-basic-block DPTR / constant / symbol-address tracking */
    I8051DptrKind        dptr_kind;
    MPReg                dptr_base;
    int16_t              dptr_disp;
    const char          *dptr_sym;
    int64_t              dptr_sym_off;
    bool                 reg_imm_ok[16];
    uint16_t             reg_imm[16];
    bool                 reg_sym_ok[16];
    const char          *reg_sym[16];
    int64_t              reg_sym_off[16];

    /* Per-function branch & jump-table fixups */
    I8051Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} I8051EncCtx;

/* =========================================================================
 * Register, Section & Fixup Helpers
 * ========================================================================= */

static void state_reset_all(I8051EncCtx *ctx) {
    ctx->dptr_kind = DPTR_UNKNOWN;
    for (uint32_t i = 0u; i < 16u; ++i) {
        ctx->reg_imm_ok[i] = false;
        ctx->reg_sym_ok[i] = false;
    }
}

static void state_kill_reg(I8051EncCtx *ctx, MPReg r) {
    uint32_t idx = (uint32_t)r & 15u;
    ctx->reg_imm_ok[idx] = false;
    ctx->reg_sym_ok[idx] = false;
    if (ctx->dptr_kind == DPTR_REG_DISP && ((uint32_t)ctx->dptr_base & 15u) == idx) {
        ctx->dptr_kind = DPTR_UNKNOWN;
    }
}

/* Direct IRAM byte address for 16-bit register pair r (is_hi: 0=lo, 1=hi). */
static uint8_t reg_iram_addr(MPReg r, bool is_hi) {
    static const uint8_t LO_ADDR[16] = {
        0x00u, /* r0  = R0:R1 */
        0x02u, /* r1  = R2:R3 */
        0x04u, /* r2  = R4:R5 */
        0x06u, /* r3  = R6:R7 */
        0x20u, /* r4  */
        0x22u, /* r5  */
        0x24u, /* r6  */
        0x26u, /* r7  */
        0x28u, /* r8  */
        0x2Au, /* r9  */
        0x2Cu, /* r10 */
        0x2Eu, /* r11 (SCRATCH_GP0) */
        0x08u, /* r12 (SCRATCH_GP1) */
        0x0Au, /* r13 (SCRATCH_GP2) */
        0x0Cu, /* r14 (SPX) */
        0x0Eu  /* r15 (FPX) */
    };
    return (uint8_t)(LO_ADDR[(uint32_t)r & 15u] + (is_hi ? 1u : 0u));
}

static bool reg_is_bank0(MPReg r) {
    return ((uint32_t)r & 15u) <= 3u;
}

/* Bank 0 register number 0..7 (only valid when reg_is_bank0(r)). */
static uint8_t reg_rn(MPReg r, bool is_hi) {
    return (uint8_t)((((uint32_t)r & 3u) << 1u) + (is_hi ? 1u : 0u));
}

static inline uint64_t cur_pos(const I8051EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static inline void emit_u8(I8051EncCtx *ctx, uint8_t v) {
    pir_obj_emit_u8(ctx->obj, ctx->cur_sec, v);
}

static inline void patch_u8(I8051EncCtx *ctx, uint64_t pos, uint8_t v) {
    PirObjSec *s = &ctx->obj->secs[ctx->cur_sec];
    if (s->is_nobits || pos >= s->len) abort();
    s->data[pos] = v;
}

static void add_fixup(I8051EncCtx *ctx, I8051FixKind kind, uint64_t pos,
                      uint32_t target_b, int64_t addend) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 64u;
        I8051Fixup *nf = (I8051Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(I8051Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    I8051Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->addend   = addend;
}

static uint32_t redir_blk(const I8051EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

/* =========================================================================
 * MCS-51 Hardware Instruction Encoders (1/2/3-Byte Instructions)
 * ========================================================================= */

/* 1-byte fixed opcodes */
static inline void enc_ret(I8051EncCtx *ctx)        { emit_u8(ctx, 0x22u); }
static inline void enc_rr_a(I8051EncCtx *ctx)       { emit_u8(ctx, 0x03u); }
static inline void enc_rrc_a(I8051EncCtx *ctx)      { emit_u8(ctx, 0x13u); }
static inline void enc_rl_a(I8051EncCtx *ctx)       { emit_u8(ctx, 0x23u); }
static inline void enc_rlc_a(I8051EncCtx *ctx)      { emit_u8(ctx, 0x33u); }
static inline void enc_swap_a(I8051EncCtx *ctx)     { emit_u8(ctx, 0xC4u); }
static inline void enc_mul_ab(I8051EncCtx *ctx)     { emit_u8(ctx, 0xA4u); }
static inline void enc_inc_dptr(I8051EncCtx *ctx)   { emit_u8(ctx, 0xA3u); }
static inline void enc_clr_a(I8051EncCtx *ctx)      { emit_u8(ctx, 0xE4u); }
static inline void enc_clr_c(I8051EncCtx *ctx)      { emit_u8(ctx, 0xC3u); }
static inline void enc_cpl_c(I8051EncCtx *ctx)      { emit_u8(ctx, 0xB3u); }
static inline void enc_movx_a_dptr(I8051EncCtx *ctx){ emit_u8(ctx, 0xE0u); }
static inline void enc_movx_dptr_a(I8051EncCtx *ctx){ emit_u8(ctx, 0xF0u); }
static inline void enc_jmp_a_dptr(I8051EncCtx *ctx) { emit_u8(ctx, 0x73u); }
static inline void enc_trap(I8051EncCtx *ctx)       { emit_u8(ctx, 0xA5u); }

/* Bit instructions (2 bytes) */
static inline void enc_clr_bit(I8051EncCtx *ctx, uint8_t bit)   { emit_u8(ctx, 0xC2u); emit_u8(ctx, bit); }
static inline void enc_cpl_bit(I8051EncCtx *ctx, uint8_t bit)   { emit_u8(ctx, 0xB2u); emit_u8(ctx, bit); }
static inline void enc_mov_c_bit(I8051EncCtx *ctx, uint8_t bit) { emit_u8(ctx, 0xA2u); emit_u8(ctx, bit); }

/* Stack PUSH/POP direct (2 bytes) */
static inline void enc_push_dir(I8051EncCtx *ctx, uint8_t dir)  { emit_u8(ctx, 0xC0u); emit_u8(ctx, dir); }
static inline void enc_pop_dir(I8051EncCtx *ctx, uint8_t dir)   { emit_u8(ctx, 0xD0u); emit_u8(ctx, dir); }

/* INC / DEC on reg_op(r, is_hi) */
static inline void enc_inc_reg(I8051EncCtx *ctx, MPReg r, bool is_hi) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(0x08u + reg_rn(r, is_hi)));
    } else {
        emit_u8(ctx, 0x05u);
        emit_u8(ctx, reg_iram_addr(r, is_hi));
    }
}

static inline void enc_dec_reg(I8051EncCtx *ctx, MPReg r, bool is_hi) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(0x18u + reg_rn(r, is_hi)));
    } else {
        emit_u8(ctx, 0x15u);
        emit_u8(ctx, reg_iram_addr(r, is_hi));
    }
}

/* ALU A, #imm8 / direct / reg_op(r, is_hi) */
static inline void enc_alu_a_imm(I8051EncCtx *ctx, uint8_t base_op, uint8_t imm) {
    emit_u8(ctx, base_op);
    emit_u8(ctx, imm);
}

static inline void enc_alu_a_dir(I8051EncCtx *ctx, uint8_t base_op, uint8_t dir) {
    emit_u8(ctx, (uint8_t)(base_op + 1u));
    emit_u8(ctx, dir);
}

static inline void enc_alu_a_reg(I8051EncCtx *ctx, uint8_t base_op, MPReg r, bool is_hi) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(base_op + 4u + reg_rn(r, is_hi)));
    } else {
        emit_u8(ctx, (uint8_t)(base_op + 1u));
        emit_u8(ctx, reg_iram_addr(r, is_hi));
    }
}

/* Logical direct, A (2 bytes: ORL=0x42, ANL=0x52, XRL=0x62) */
static inline void enc_logic_dir_a(I8051EncCtx *ctx, uint8_t op_dir_a, uint8_t dir) {
    emit_u8(ctx, op_dir_a);
    emit_u8(ctx, dir);
}

/* Logical direct, #imm8 (3 bytes: ORL=0x43, ANL=0x53, XRL=0x63) */
static inline void enc_logic_dir_imm(I8051EncCtx *ctx, uint8_t op_dir_imm, uint8_t dir, uint8_t imm) {
    emit_u8(ctx, op_dir_imm);
    emit_u8(ctx, dir);
    emit_u8(ctx, imm);
}

/* MOV variants */
static inline void enc_mov_a_imm(I8051EncCtx *ctx, uint8_t imm) {
    emit_u8(ctx, 0x74u);
    emit_u8(ctx, imm);
}

static inline void enc_mov_a_dir(I8051EncCtx *ctx, uint8_t dir) {
    emit_u8(ctx, 0xE5u);
    emit_u8(ctx, dir);
}

static inline void enc_mov_a_reg(I8051EncCtx *ctx, MPReg r, bool is_hi) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(0xE8u + reg_rn(r, is_hi)));
    } else {
        emit_u8(ctx, 0xE5u);
        emit_u8(ctx, reg_iram_addr(r, is_hi));
    }
}

static inline void enc_mov_dir_a(I8051EncCtx *ctx, uint8_t dir) {
    emit_u8(ctx, 0xF5u);
    emit_u8(ctx, dir);
}

static inline void enc_mov_reg_a(I8051EncCtx *ctx, MPReg r, bool is_hi) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(0xF8u + reg_rn(r, is_hi)));
    } else {
        emit_u8(ctx, 0xF5u);
        emit_u8(ctx, reg_iram_addr(r, is_hi));
    }
}

static inline void enc_mov_dir_imm(I8051EncCtx *ctx, uint8_t dir, uint8_t imm) {
    emit_u8(ctx, 0x75u);
    emit_u8(ctx, dir);
    emit_u8(ctx, imm);
}

static inline void enc_mov_reg_imm(I8051EncCtx *ctx, MPReg r, bool is_hi, uint8_t imm) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(0x78u + reg_rn(r, is_hi)));
        emit_u8(ctx, imm);
    } else {
        emit_u8(ctx, 0x75u);
        emit_u8(ctx, reg_iram_addr(r, is_hi));
        emit_u8(ctx, imm);
    }
}

static inline void enc_mov_rn_dir(I8051EncCtx *ctx, uint8_t rn, uint8_t src_dir) {
    emit_u8(ctx, (uint8_t)(0xA8u + rn));
    emit_u8(ctx, src_dir);
}

static inline void enc_mov_dir_rn(I8051EncCtx *ctx, uint8_t dst_dir, uint8_t rn) {
    emit_u8(ctx, (uint8_t)(0x88u + rn));
    emit_u8(ctx, dst_dir);
}

/* MCS-51 MOV dst_dir, src_dir is encoded 0x85, src_dir, dst_dir (SOURCE FIRST!). */
static inline void enc_mov_dir_dir(I8051EncCtx *ctx, uint8_t dst_dir, uint8_t src_dir) {
    emit_u8(ctx, 0x85u);
    emit_u8(ctx, src_dir);
    emit_u8(ctx, dst_dir);
}

/* MOV dst_dir, reg_op(s, s_hi) (e.g. MOV DPL/DPH/B, reg_op) */
static inline void enc_mov_dir_reg(I8051EncCtx *ctx, uint8_t dst_dir, MPReg s, bool s_hi) {
    if (reg_is_bank0(s)) {
        enc_mov_dir_rn(ctx, dst_dir, reg_rn(s, s_hi));
    } else {
        enc_mov_dir_dir(ctx, dst_dir, reg_iram_addr(s, s_hi));
    }
}

/* MOV reg_op(d, d_hi), src_dir (e.g. MOV reg_op, T0) */
static inline void enc_mov_reg_dir(I8051EncCtx *ctx, MPReg d, bool d_hi, uint8_t src_dir) {
    if (reg_is_bank0(d)) {
        enc_mov_rn_dir(ctx, reg_rn(d, d_hi), src_dir);
    } else {
        enc_mov_dir_dir(ctx, reg_iram_addr(d, d_hi), src_dir);
    }
}

/* Copy one byte dst_byte = src_byte without clobbering A (2 MC always). */
static void emit_mov_byte(I8051EncCtx *ctx, MPReg d, bool d_hi, MPReg s, bool s_hi) {
    if (d == s && d_hi == s_hi) return;
    if (reg_is_bank0(d)) {
        enc_mov_rn_dir(ctx, reg_rn(d, d_hi), reg_iram_addr(s, s_hi));
    } else if (reg_is_bank0(s)) {
        enc_mov_dir_rn(ctx, reg_iram_addr(d, d_hi), reg_rn(s, s_hi));
    } else {
        enc_mov_dir_dir(ctx, reg_iram_addr(d, d_hi), reg_iram_addr(s, s_hi));
    }
}

/* MOV reg_op(d, is_hi), #lo8/#hi8(sym + addend) */
static void enc_mov_reg_sym8(I8051EncCtx *ctx, MPReg d, bool is_hi,
                             uint32_t sym_idx, uint32_t reloc_type, int64_t addend) {
    if (reg_is_bank0(d)) {
        emit_u8(ctx, (uint8_t)(0x78u + reg_rn(d, is_hi)));
    } else {
        emit_u8(ctx, 0x75u);
        emit_u8(ctx, reg_iram_addr(d, is_hi));
    }
    uint64_t imm_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, imm_pos, sym_idx, reloc_type, addend);
}

/* MOV DPTR, #sym + addend (0x90 hi lo, R_8051_16_BE at inst_pos + 1) */
static void enc_mov_dptr_sym(I8051EncCtx *ctx, const char *sname, int64_t addend) {
    uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, sname, false);
    emit_u8(ctx, 0x90u);
    uint64_t addr_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    emit_u8(ctx, 0x00u);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, addr_pos, sym_idx, R_8051_16_BE, addend);
}

/* LCALL sym (0x12 hi lo, R_8051_16_BE at inst_pos + 1) */
static void enc_lcall_sym(I8051EncCtx *ctx, const char *sname) {
    uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, sname, false);
    emit_u8(ctx, 0x12u);
    uint64_t addr_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    emit_u8(ctx, 0x00u);
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, addr_pos, sym_idx, R_8051_16_BE, 0);
}

/* Local intra-instruction branch helpers */
static uint64_t enc_rel8_fwd(I8051EncCtx *ctx, uint8_t op) {
    emit_u8(ctx, op);
    uint64_t rel_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    return rel_pos;
}

static uint64_t enc_bit_rel8_fwd(I8051EncCtx *ctx, uint8_t op, uint8_t bit) {
    emit_u8(ctx, op);
    emit_u8(ctx, bit);
    uint64_t rel_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    return rel_pos;
}

static void patch_rel8_here(I8051EncCtx *ctx, uint64_t rel_pos) {
    int64_t rel = (int64_t)cur_pos(ctx) - (int64_t)(rel_pos + 1u);
    if (rel < -128 || rel > 127) {
        ctx->encode_err = true;
        return;
    }
    patch_u8(ctx, rel_pos, (uint8_t)(int8_t)rel);
}

static void enc_djnz_dir_bwd(I8051EncCtx *ctx, uint8_t dir, uint64_t target_pos) {
    emit_u8(ctx, 0xD5u);
    emit_u8(ctx, dir);
    int64_t rel = (int64_t)target_pos - (int64_t)(cur_pos(ctx) + 1u);
    if (rel < -128 || rel > 127) {
        ctx->encode_err = true;
        emit_u8(ctx, 0x00u);
        return;
    }
    emit_u8(ctx, (uint8_t)(int8_t)rel);
}

/* Inter-block branch helpers */
static void enc_ljmp_blk(I8051EncCtx *ctx, uint32_t tgt_blk) {
    emit_u8(ctx, 0x02u);
    uint64_t addr_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    emit_u8(ctx, 0x00u);
    add_fixup(ctx, I8051_FIX_ABS16_BE_BLK, addr_pos, tgt_blk, 0);
}

static void enc_rel8_blk(I8051EncCtx *ctx, uint8_t op, uint32_t tgt_blk) {
    emit_u8(ctx, op);
    uint64_t rel_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    add_fixup(ctx, I8051_FIX_REL8_BLK, rel_pos, tgt_blk, 0);
}

static void enc_bit_rel8_blk(I8051EncCtx *ctx, uint8_t op, uint8_t bit, uint32_t tgt_blk) {
    emit_u8(ctx, op);
    emit_u8(ctx, bit);
    uint64_t rel_pos = cur_pos(ctx);
    emit_u8(ctx, 0x00u);
    add_fixup(ctx, I8051_FIX_REL8_BLK, rel_pos, tgt_blk, 0);
}

static void enc_cjne_reg_imm_blk(I8051EncCtx *ctx, MPReg r, bool is_hi,
                                 uint8_t imm, uint32_t tgt_blk) {
    if (reg_is_bank0(r)) {
        emit_u8(ctx, (uint8_t)(0xB8u + reg_rn(r, is_hi)));
        emit_u8(ctx, imm);
        uint64_t rel_pos = cur_pos(ctx);
        emit_u8(ctx, 0x00u);
        add_fixup(ctx, I8051_FIX_REL8_BLK, rel_pos, tgt_blk, 0);
    } else {
        enc_mov_a_reg(ctx, r, is_hi);
        emit_u8(ctx, 0xB4u);
        emit_u8(ctx, imm);
        uint64_t rel_pos = cur_pos(ctx);
        emit_u8(ctx, 0x00u);
        add_fixup(ctx, I8051_FIX_REL8_BLK, rel_pos, tgt_blk, 0);
    }
}

/* =========================================================================
 * Mid-Level Lowering Helpers (Exact Parity with i8051_asm.c)
 * ========================================================================= */

static void emit_load_dptr(I8051EncCtx *ctx, MPReg base, int16_t disp) {
    uint32_t bidx = (uint32_t)base & 15u;

    /* Fast path 1: base holds a known symbol+off -> MOV DPTR, #sym+(off+disp)
     * or reuse/INC DPTR if already pointing at the same symbol. */
    if (ctx->reg_sym_ok[bidx]) {
        const char *sname = ctx->reg_sym[bidx];
        int64_t soff = ctx->reg_sym_off[bidx] + (int64_t)disp;
        if (ctx->dptr_kind == DPTR_SYM_OFF && ctx->dptr_sym == sname) {
            int64_t delta = soff - ctx->dptr_sym_off;
            if (delta == 0) return;
            if (delta == 1) {
                enc_inc_dptr(ctx);
                ctx->dptr_sym_off = soff;
                return;
            }
        }
        enc_mov_dptr_sym(ctx, sname, soff);
        ctx->dptr_kind    = DPTR_SYM_OFF;
        ctx->dptr_sym     = sname;
        ctx->dptr_sym_off = soff;
        return;
    }

    /* Fast path 2: DPTR already holds base + prev_disp within [0..3] bytes. */
    if (ctx->dptr_kind == DPTR_REG_DISP && ((uint32_t)ctx->dptr_base & 15u) == bidx) {
        uint16_t diff = (uint16_t)((uint16_t)disp - (uint16_t)ctx->dptr_disp);
        if (diff == 0u) return;
        uint16_t max_inc = (disp == 0) ? 1u : 3u;
        if (diff <= max_inc) {
            for (uint16_t k = 0u; k < diff; ++k) enc_inc_dptr(ctx);
            ctx->dptr_disp = disp;
            return;
        }
    }

    uint16_t udisp = (uint16_t)disp;
    uint8_t dlo = (uint8_t)(udisp & 0xFFu);
    uint8_t dhi = (uint8_t)((udisp >> 8u) & 0xFFu);
    if (udisp == 0u) {
        enc_mov_dir_reg(ctx, I8051_SFR_DPL, base, false);
        enc_mov_dir_reg(ctx, I8051_SFR_DPH, base, true);
    } else if (dlo == 0u) {
        enc_mov_dir_reg(ctx, I8051_SFR_DPL, base, false);
        enc_mov_a_reg(ctx, base, true);
        enc_alu_a_imm(ctx, MCS51_ALU_ADD, dhi);
        enc_mov_dir_a(ctx, I8051_SFR_DPH);
    } else {
        enc_mov_a_reg(ctx, base, false);
        enc_alu_a_imm(ctx, MCS51_ALU_ADD, dlo);
        enc_mov_dir_a(ctx, I8051_SFR_DPL);
        enc_mov_a_reg(ctx, base, true);
        enc_alu_a_imm(ctx, MCS51_ALU_ADDC, dhi);
        enc_mov_dir_a(ctx, I8051_SFR_DPH);
    }
    ctx->dptr_kind = DPTR_REG_DISP;
    ctx->dptr_base = base;
    ctx->dptr_disp = disp;
}

static void dptr_advance_1(I8051EncCtx *ctx) {
    if (ctx->dptr_kind == DPTR_REG_DISP) {
        ctx->dptr_disp = (int16_t)((uint16_t)ctx->dptr_disp + 1u);
    } else if (ctx->dptr_kind == DPTR_SYM_OFF) {
        ctx->dptr_sym_off += 1;
    }
}

static bool i8051_can_short_jump(const I8051EncCtx *ctx, uint32_t tgt_blk) {
    if (ctx->force_long_br || !ctx->blk_est_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_est_off[tgt_blk] - ctx->blk_est_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_est_off[ctx->cur_blk + 1u] - ctx->blk_est_off[tgt_blk];
    }
    return dist <= 116u;
}

static void emit_jmp_blk(I8051EncCtx *ctx, uint32_t tgt_blk) {
    if (i8051_can_short_jump(ctx, tgt_blk)) {
        enc_rel8_blk(ctx, MCS51_OP_SJMP, tgt_blk);
    } else {
        enc_ljmp_blk(ctx, tgt_blk);
    }
}

static void emit_cond_blk(I8051EncCtx *ctx, uint8_t true_op, uint8_t inv_op, uint32_t tgt_blk) {
    if (i8051_can_short_jump(ctx, tgt_blk)) {
        enc_rel8_blk(ctx, true_op, tgt_blk);
    } else {
        /* inv_op +3 over 3-byte LJMP tgt_blk */
        emit_u8(ctx, inv_op);
        emit_u8(ctx, 0x03u);
        enc_ljmp_blk(ctx, tgt_blk);
    }
}

static void emit_bit_cond_blk(I8051EncCtx *ctx, bool jump_if_set, uint8_t bit_addr, uint32_t tgt_blk) {
    uint8_t top = jump_if_set ? MCS51_OP_JB : MCS51_OP_JNB;
    uint8_t iop = jump_if_set ? MCS51_OP_JNB : MCS51_OP_JB;
    if (i8051_can_short_jump(ctx, tgt_blk)) {
        enc_bit_rel8_blk(ctx, top, bit_addr, tgt_blk);
    } else {
        /* iop bit_addr, +3 over 3-byte LJMP tgt_blk */
        emit_u8(ctx, iop);
        emit_u8(ctx, bit_addr);
        emit_u8(ctx, 0x03u);
        enc_ljmp_blk(ctx, tgt_blk);
    }
}

typedef enum {
    I8051_CMP_NORMAL = 0,
    I8051_CMP_ALWAYS_TRUE,
    I8051_CMP_ALWAYS_FALSE
} I8051CmpKind;

/* Normalize immediate comparison lhs <cc> imm into {EQ, NE, LT, GE, CC, CS}. */
static I8051CmpKind i8051_norm_cmp_imm(MCond cc, uint8_t w, uint16_t raw_imm,
                                       MCond *out_cc, uint16_t *out_imm) {
    uint16_t imm  = (w == 1u) ? (uint16_t)(raw_imm & 0xFFu) : raw_imm;
    uint16_t smax = (w == 1u) ? 0x007Fu : 0x7FFFu;
    uint16_t smin = (w == 1u) ? 0x0080u : 0x8000u;
    uint16_t umax = (w == 1u) ? 0x00FFu : 0xFFFFu;
    *out_cc  = cc;
    *out_imm = imm;
    switch ((unsigned)cc) {
        case MCOND_EQ:
        case MCOND_NE:
            return I8051_CMP_NORMAL;
        case MCOND_LT:
            if (imm == smin) return I8051_CMP_ALWAYS_FALSE;
            return I8051_CMP_NORMAL;
        case MCOND_GE:
            if (imm == smin) return I8051_CMP_ALWAYS_TRUE;
            return I8051_CMP_NORMAL;
        case MCOND_GT:
            if (imm == smax) return I8051_CMP_ALWAYS_FALSE;
            *out_cc  = MCOND_GE;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_LE:
            if (imm == smax) return I8051_CMP_ALWAYS_TRUE;
            *out_cc  = MCOND_LT;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return I8051_CMP_ALWAYS_FALSE;
            return I8051_CMP_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return I8051_CMP_ALWAYS_TRUE;
            return I8051_CMP_NORMAL;
        case MCOND_HI:
            if (imm == umax) return I8051_CMP_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_cc  = MCOND_NE;
                *out_imm = 0u;
                return I8051_CMP_NORMAL;
            }
            *out_cc  = MCOND_CS;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        case MCOND_LS:
            if (imm == umax) return I8051_CMP_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_cc  = MCOND_EQ;
                *out_imm = 0u;
                return I8051_CMP_NORMAL;
            }
            *out_cc  = MCOND_CC;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return I8051_CMP_NORMAL;
        default:
            return I8051_CMP_NORMAL;
    }
}

static MCond i8051_swap_cond(MCond cc) {
    switch ((unsigned)cc) {
        case MCOND_GT: return MCOND_LT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_HI: return MCOND_CC;
        case MCOND_LS: return MCOND_CS;
        case MCOND_LT: return MCOND_GT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_CS: return MCOND_LS;
        default:       return cc;
    }
}

/* Emit compare-and-branch for lhs <cc> rhs_op (width 1 or 2). */
static void emit_cmp_br(I8051EncCtx *ctx, uint8_t w, MPReg lhs,
                        const MOperand *rhs_op, MCond cc, uint32_t tgt_blk) {
    bool is_imm  = (rhs_op->kind == MOP_IMM);
    uint16_t imm = 0u;
    MPReg rhs    = I8051_R0;

    if (is_imm) {
        I8051CmpKind ck = i8051_norm_cmp_imm(cc, w, (uint16_t)(rhs_op->u.imm & 0xFFFF), &cc, &imm);
        if (ck == I8051_CMP_ALWAYS_FALSE) return;
        if (ck == I8051_CMP_ALWAYS_TRUE) {
            emit_jmp_blk(ctx, tgt_blk);
            return;
        }
    } else {
        rhs = rhs_op->u.preg;
        if (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS) {
            MPReg tmp = lhs;
            lhs = rhs;
            rhs = tmp;
            cc  = i8051_swap_cond(cc);
        }
    }

    uint8_t ilo = (uint8_t)(imm & 0xFFu);
    uint8_t ihi = (uint8_t)((imm >> 8u) & 0xFFu);

    /* Fast path: signed < 0 / >= 0 via sign bit (bit 7 of hi or lo byte). */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        bool sign_hi = (w == 2u);
        uint8_t addr = reg_iram_addr(lhs, sign_hi);
        if (addr >= 0x20u && addr <= 0x2Fu) {
            uint8_t bit = (uint8_t)(((addr - 0x20u) << 3u) | 7u);
            emit_bit_cond_blk(ctx, (cc == MCOND_LT), bit, tgt_blk);
        } else {
            enc_mov_a_reg(ctx, lhs, sign_hi);
            emit_bit_cond_blk(ctx, (cc == MCOND_LT), I8051_BIT_ACC7, tgt_blk);
        }
        return;
    }

    /* EQ / NE */
    if (cc == MCOND_EQ || cc == MCOND_NE) {
        if (is_imm && imm == 0u) {
            enc_mov_a_reg(ctx, lhs, false);
            if (w == 2u) enc_alu_a_reg(ctx, MCS51_ALU_ORL, lhs, true);
            emit_cond_blk(ctx,
                          (cc == MCOND_EQ) ? MCS51_OP_JZ  : MCS51_OP_JNZ,
                          (cc == MCOND_EQ) ? MCS51_OP_JNZ : MCS51_OP_JZ,
                          tgt_blk);
            return;
        }
        if (w == 1u) {
            if (is_imm && cc == MCOND_NE && i8051_can_short_jump(ctx, tgt_blk)) {
                enc_cjne_reg_imm_blk(ctx, lhs, false, ilo, tgt_blk);
                return;
            }
            enc_mov_a_reg(ctx, lhs, false);
            if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ilo);
            else        enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, false);
            emit_cond_blk(ctx,
                          (cc == MCOND_EQ) ? MCS51_OP_JZ  : MCS51_OP_JNZ,
                          (cc == MCOND_EQ) ? MCS51_OP_JNZ : MCS51_OP_JZ,
                          tgt_blk);
            return;
        }
        /* w == 2 EQ / NE */
        if (cc == MCOND_NE) {
            if (is_imm && reg_is_bank0(lhs) && i8051_can_short_jump(ctx, tgt_blk)) {
                enc_cjne_reg_imm_blk(ctx, lhs, false, ilo, tgt_blk);
                enc_cjne_reg_imm_blk(ctx, lhs, true,  ihi, tgt_blk);
                return;
            }
            enc_mov_a_reg(ctx, lhs, false);
            if (is_imm) {
                if (ilo != 0u) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ilo);
            } else {
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, false);
            }
            emit_cond_blk(ctx, MCS51_OP_JNZ, MCS51_OP_JZ, tgt_blk);
            enc_mov_a_reg(ctx, lhs, true);
            if (is_imm) {
                if (ihi != 0u) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ihi);
            } else {
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, true);
            }
            emit_cond_blk(ctx, MCS51_OP_JNZ, MCS51_OP_JZ, tgt_blk);
        } else {
            enc_mov_a_reg(ctx, lhs, false);
            if (is_imm) {
                if (ilo != 0u) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ilo);
            } else {
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, false);
            }
            uint64_t jnz_cne = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
            enc_mov_a_reg(ctx, lhs, true);
            if (is_imm) {
                if (ihi != 0u) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ihi);
            } else {
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, true);
            }
            emit_cond_blk(ctx, MCS51_OP_JZ, MCS51_OP_JNZ, tgt_blk);
            patch_rel8_here(ctx, jnz_cne);
        }
        return;
    }

    /* Unsigned CC (<u) / CS (>=u) and Signed LT (<s) / GE (>=s): lhs - rhs via SUBB. */
    enc_clr_c(ctx);
    enc_mov_a_reg(ctx, lhs, false);
    if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_SUBB, ilo);
    else        enc_alu_a_reg(ctx, MCS51_ALU_SUBB, rhs, false);
    if (w == 2u) {
        enc_mov_a_reg(ctx, lhs, true);
        if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_SUBB, ihi);
        else        enc_alu_a_reg(ctx, MCS51_ALU_SUBB, rhs, true);
    }

    if (cc == MCOND_CC || cc == MCOND_CS) {
        emit_cond_blk(ctx,
                      (cc == MCOND_CC) ? MCS51_OP_JC  : MCS51_OP_JNC,
                      (cc == MCOND_CC) ? MCS51_OP_JNC : MCS51_OP_JC,
                      tgt_blk);
        return;
    }

    /* Signed LT / GE: (ACC.7 ^ PSW.2) == 1 iff LT. */
    emit_u8(ctx, MCS51_OP_JNB);
    emit_u8(ctx, I8051_BIT_OV);
    emit_u8(ctx, 0x02u); /* skip 2-byte CPL 0xE7 */
    enc_cpl_bit(ctx, I8051_BIT_ACC7);
    emit_bit_cond_blk(ctx, (cc == MCOND_LT), I8051_BIT_ACC7, tgt_blk);
}

/* Emit dst = (lhs <cc> rhs_op) ? 1 : 0 (sets full 16-bit pair: lo=0/1, hi=0). */
static void emit_cmp_set(I8051EncCtx *ctx, uint8_t w, MPReg dst, MPReg lhs,
                         const MOperand *rhs_op, MCond cc) {
    bool is_imm  = (rhs_op->kind == MOP_IMM);
    uint16_t imm = 0u;
    MPReg rhs    = I8051_R0;

    if (is_imm) {
        I8051CmpKind ck = i8051_norm_cmp_imm(cc, w, (uint16_t)(rhs_op->u.imm & 0xFFFF), &cc, &imm);
        if (ck == I8051_CMP_ALWAYS_FALSE) {
            enc_mov_reg_imm(ctx, dst, false, 0u);
            enc_mov_reg_imm(ctx, dst, true,  0u);
            return;
        }
        if (ck == I8051_CMP_ALWAYS_TRUE) {
            enc_mov_reg_imm(ctx, dst, false, 1u);
            enc_mov_reg_imm(ctx, dst, true,  0u);
            return;
        }
    } else {
        rhs = rhs_op->u.preg;
        if (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS) {
            MPReg tmp = lhs;
            lhs = rhs;
            rhs = tmp;
            cc  = i8051_swap_cond(cc);
        }
    }

    uint8_t ilo = (uint8_t)(imm & 0xFFu);
    uint8_t ihi = (uint8_t)((imm >> 8u) & 0xFFu);

    /* Branchless unsigned CC (<u) / CS (>=u): CY -> A via RLC A. */
    if (cc == MCOND_CC || cc == MCOND_CS) {
        enc_clr_c(ctx);
        enc_mov_a_reg(ctx, lhs, false);
        if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_SUBB, ilo);
        else        enc_alu_a_reg(ctx, MCS51_ALU_SUBB, rhs, false);
        if (w == 2u) {
            enc_mov_a_reg(ctx, lhs, true);
            if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_SUBB, ihi);
            else        enc_alu_a_reg(ctx, MCS51_ALU_SUBB, rhs, true);
        }
        if (cc == MCOND_CS) enc_cpl_c(ctx);
        enc_clr_a(ctx);
        enc_rlc_a(ctx);
        enc_mov_reg_a(ctx, dst, false);
        enc_mov_reg_imm(ctx, dst, true, 0u);
        return;
    }

    /* Branchless signed < 0 / >= 0: sign bit -> C -> RLC A. */
    if (is_imm && imm == 0u && (cc == MCOND_LT || cc == MCOND_GE)) {
        enc_mov_a_reg(ctx, lhs, (w == 2u));
        enc_rlc_a(ctx);
        if (cc == MCOND_GE) enc_cpl_c(ctx);
        enc_clr_a(ctx);
        enc_rlc_a(ctx);
        enc_mov_reg_a(ctx, dst, false);
        enc_mov_reg_imm(ctx, dst, true, 0u);
        return;
    }

    /* Branchless signed LT / GE: SUBB -> N^OV -> C -> RLC A. */
    if (cc == MCOND_LT || cc == MCOND_GE) {
        enc_clr_c(ctx);
        enc_mov_a_reg(ctx, lhs, false);
        if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_SUBB, ilo);
        else        enc_alu_a_reg(ctx, MCS51_ALU_SUBB, rhs, false);
        if (w == 2u) {
            enc_mov_a_reg(ctx, lhs, true);
            if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_SUBB, ihi);
            else        enc_alu_a_reg(ctx, MCS51_ALU_SUBB, rhs, true);
        }
        emit_u8(ctx, MCS51_OP_JNB);
        emit_u8(ctx, I8051_BIT_OV);
        emit_u8(ctx, 0x02u); /* skip 2-byte CPL 0xE7 */
        enc_cpl_bit(ctx, I8051_BIT_ACC7);
        enc_rlc_a(ctx);
        if (cc == MCOND_GE) enc_cpl_c(ctx);
        enc_clr_a(ctx);
        enc_rlc_a(ctx);
        enc_mov_reg_a(ctx, dst, false);
        enc_mov_reg_imm(ctx, dst, true, 0u);
        return;
    }

    /* EQ / NE: compute diff_or = (lhs_lo ^ rhs_lo) | (lhs_hi ^ rhs_hi), then set 0/1. */
    if (is_imm && imm == 0u) {
        enc_mov_a_reg(ctx, lhs, false);
        if (w == 2u) enc_alu_a_reg(ctx, MCS51_ALU_ORL, lhs, true);
    } else if (w == 1u) {
        enc_mov_a_reg(ctx, lhs, false);
        if (is_imm) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ilo);
        else        enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, false);
    } else {
        enc_mov_a_reg(ctx, lhs, false);
        if (is_imm) {
            if (ilo != 0u) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ilo);
        } else {
            enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, false);
        }
        enc_mov_dir_a(ctx, I8051_SFR_B);
        enc_mov_a_reg(ctx, lhs, true);
        if (is_imm) {
            if (ihi != 0u) enc_alu_a_imm(ctx, MCS51_ALU_XRL, ihi);
        } else {
            enc_alu_a_reg(ctx, MCS51_ALU_XRL, rhs, true);
        }
        enc_alu_a_dir(ctx, MCS51_ALU_ORL, I8051_SFR_B);
    }

    /* Now A == 0 iff equal. */
    if (cc == MCOND_NE) {
        emit_u8(ctx, MCS51_OP_JZ);
        emit_u8(ctx, 0x02u); /* skip 2-byte MOV A, #1 */
        enc_mov_a_imm(ctx, 1u);
        enc_mov_reg_a(ctx, dst, false);
        enc_mov_reg_imm(ctx, dst, true, 0u);
    } else {
        enc_mov_reg_imm(ctx, dst, false, 1u);
        uint64_t jz_cm = enc_rel8_fwd(ctx, MCS51_OP_JZ);
        enc_mov_reg_imm(ctx, dst, false, 0u);
        patch_rel8_here(ctx, jz_cm);
        enc_mov_reg_imm(ctx, dst, true, 0u);
    }
}

/* =========================================================================
 * Per-MIR-Instruction Encoder (Exact Parity with i8051_asm.c)
 * ========================================================================= */

static bool encode_inst(I8051EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_AVR_LI: {
            MPReg d = ins->ops[0].u.preg;
            uint16_t v = (uint16_t)(ins->ops[1].u.imm & 0xFFFF);
            uint32_t didx = (uint32_t)d & 15u;
            if (ctx->reg_imm_ok[didx] && ctx->reg_imm[didx] == v) return true;
            uint8_t lo = (uint8_t)(v & 0xFFu);
            uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
            if (!reg_is_bank0(d) && lo == hi) {
                if (lo == 0u) enc_clr_a(ctx);
                else          enc_mov_a_imm(ctx, lo);
                enc_mov_dir_a(ctx, reg_iram_addr(d, false));
                enc_mov_dir_a(ctx, reg_iram_addr(d, true));
            } else {
                enc_mov_reg_imm(ctx, d, false, lo);
                enc_mov_reg_imm(ctx, d, true,  hi);
            }
            state_kill_reg(ctx, d);
            ctx->reg_imm_ok[didx] = true;
            ctx->reg_imm[didx]    = v;
            return true;
        }

        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d == s) return true;
            uint32_t sidx = (uint32_t)s & 15u;
            uint32_t didx = (uint32_t)d & 15u;
            bool s_imm_ok     = ctx->reg_imm_ok[sidx];
            uint16_t s_imm    = ctx->reg_imm[sidx];
            bool s_sym_ok     = ctx->reg_sym_ok[sidx];
            const char *s_sym = ctx->reg_sym[sidx];
            int64_t s_soff    = ctx->reg_sym_off[sidx];
            if (s_imm_ok) {
                uint8_t lo = (uint8_t)(s_imm & 0xFFu);
                uint8_t hi = (uint8_t)((s_imm >> 8u) & 0xFFu);
                if (reg_is_bank0(d)) {
                    enc_mov_reg_imm(ctx, d, false, lo);
                    enc_mov_reg_imm(ctx, d, true,  hi);
                } else if (lo == hi) {
                    if (lo == 0u) enc_clr_a(ctx);
                    else          enc_mov_a_imm(ctx, lo);
                    enc_mov_dir_a(ctx, reg_iram_addr(d, false));
                    enc_mov_dir_a(ctx, reg_iram_addr(d, true));
                } else {
                    emit_mov_byte(ctx, d, false, s, false);
                    emit_mov_byte(ctx, d, true,  s, true);
                }
            } else {
                emit_mov_byte(ctx, d, false, s, false);
                emit_mov_byte(ctx, d, true,  s, true);
            }
            state_kill_reg(ctx, d);
            if (s_imm_ok) {
                ctx->reg_imm_ok[didx] = true;
                ctx->reg_imm[didx]    = s_imm;
            }
            if (s_sym_ok) {
                ctx->reg_sym_ok[didx]  = true;
                ctx->reg_sym[didx]     = s_sym;
                ctx->reg_sym_off[didx] = s_soff;
            }
            return true;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            int64_t off = ins->ops[1].u.sym.offset;
            uint32_t didx = (uint32_t)d & 15u;
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            enc_mov_reg_sym8(ctx, d, false, sym_idx, R_8051_LO8, off);
            enc_mov_reg_sym8(ctx, d, true,  sym_idx, R_8051_HI8, off);
            state_kill_reg(ctx, d);
            ctx->reg_sym_ok[didx]  = true;
            ctx->reg_sym[didx]     = ins->ops[1].u.sym.name;
            ctx->reg_sym_off[didx] = off;
            return true;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            emit_load_dptr(ctx, b, disp);
            if (ins->width == 1u) {
                enc_movx_a_dptr(ctx);
                enc_mov_reg_a(ctx, d, false);
                enc_mov_reg_imm(ctx, d, true, 0u);
            } else {
                enc_movx_a_dptr(ctx);
                enc_mov_reg_a(ctx, d, false);
                enc_inc_dptr(ctx);
                dptr_advance_1(ctx);
                enc_movx_a_dptr(ctx);
                enc_mov_reg_a(ctx, d, true);
            }
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t sidx = (uint32_t)s & 15u;
            emit_load_dptr(ctx, b, disp);
            if (ctx->reg_imm_ok[sidx]) {
                uint16_t v = ctx->reg_imm[sidx];
                uint8_t lo = (uint8_t)(v & 0xFFu);
                uint8_t hi = (uint8_t)((v >> 8u) & 0xFFu);
                if (lo == 0u) enc_clr_a(ctx);
                else          enc_mov_a_imm(ctx, lo);
                enc_movx_dptr_a(ctx);
                if (ins->width == 2u) {
                    enc_inc_dptr(ctx);
                    dptr_advance_1(ctx);
                    if (hi != lo) {
                        if (hi == 0u) enc_clr_a(ctx);
                        else          enc_mov_a_imm(ctx, hi);
                    }
                    enc_movx_dptr_a(ctx);
                }
                return true;
            }
            if (ins->width == 1u) {
                enc_mov_a_reg(ctx, s, false);
                enc_movx_dptr_a(ctx);
            } else {
                enc_mov_a_reg(ctx, s, false);
                enc_movx_dptr_a(ctx);
                enc_inc_dptr(ctx);
                dptr_advance_1(ctx);
                enc_mov_a_reg(ctx, s, true);
                enc_movx_dptr_a(ctx);
            }
            return true;
        }

        case MI_AVR_PUSH: {
            MPReg r = ins->ops[0].u.preg;
            enc_push_dir(ctx, reg_iram_addr(r, false));
            enc_push_dir(ctx, reg_iram_addr(r, true));
            return true;
        }

        case MI_AVR_POP: {
            MPReg r = ins->ops[0].u.preg;
            enc_pop_dir(ctx, reg_iram_addr(r, true));
            enc_pop_dir(ctx, reg_iram_addr(r, false));
            state_kill_reg(ctx, r);
            return true;
        }

        case MI_AVR_IN_SP: {
            MPReg d = ins->ops[0].u.preg;
            emit_mov_byte(ctx, d, false, I8051_SP, false);
            emit_mov_byte(ctx, d, true,  I8051_SP, true);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_OUT_SP: {
            MPReg s = ins->ops[0].u.preg;
            emit_mov_byte(ctx, I8051_SP, false, s, false);
            emit_mov_byte(ctx, I8051_SP, true,  s, true);
            state_kill_reg(ctx, I8051_SP);
            return true;
        }

        case MI_AVR_ADJ_SP: {
            uint16_t uimm = (uint16_t)(int16_t)ins->ops[0].u.imm;
            if (uimm == 0u) return true;
            uint8_t lo = (uint8_t)(uimm & 0xFFu);
            uint8_t hi = (uint8_t)((uimm >> 8u) & 0xFFu);
            uint8_t sp_lo = reg_iram_addr(I8051_SP, false);
            uint8_t sp_hi = reg_iram_addr(I8051_SP, true);
            if (lo == 0u) {
                enc_mov_a_dir(ctx, sp_hi);
                enc_alu_a_imm(ctx, MCS51_ALU_ADD, hi);
                enc_mov_dir_a(ctx, sp_hi);
            } else {
                enc_mov_a_dir(ctx, sp_lo);
                enc_alu_a_imm(ctx, MCS51_ALU_ADD, lo);
                enc_mov_dir_a(ctx, sp_lo);
                enc_mov_a_dir(ctx, sp_hi);
                enc_alu_a_imm(ctx, MCS51_ALU_ADDC, hi);
                enc_mov_dir_a(ctx, sp_hi);
            }
            state_kill_reg(ctx, I8051_SP);
            return true;
        }

        case MI_AVR_ADD: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            enc_mov_a_reg(ctx, a, false);
            enc_alu_a_reg(ctx, MCS51_ALU_ADD, b, false);
            enc_mov_reg_a(ctx, d, false);
            if (ins->width == 2u) {
                enc_mov_a_reg(ctx, a, true);
                enc_alu_a_reg(ctx, MCS51_ALU_ADDC, b, true);
                enc_mov_reg_a(ctx, d, true);
            }
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_SUB: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (a == b) {
                enc_mov_reg_imm(ctx, d, false, 0u);
                if (ins->width == 2u) enc_mov_reg_imm(ctx, d, true, 0u);
                state_kill_reg(ctx, d);
                if (ins->width == 2u) {
                    uint32_t didx = (uint32_t)d & 15u;
                    ctx->reg_imm_ok[didx] = true;
                    ctx->reg_imm[didx]    = 0u;
                }
                return true;
            }
            enc_clr_c(ctx);
            enc_mov_a_reg(ctx, a, false);
            enc_alu_a_reg(ctx, MCS51_ALU_SUBB, b, false);
            enc_mov_reg_a(ctx, d, false);
            if (ins->width == 2u) {
                enc_mov_a_reg(ctx, a, true);
                enc_alu_a_reg(ctx, MCS51_ALU_SUBB, b, true);
                enc_mov_reg_a(ctx, d, true);
            }
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            int16_t simm  = (int16_t)ins->ops[2].u.imm;
            uint16_t uimm = (uint16_t)simm;
            uint8_t lo    = (uint8_t)(uimm & 0xFFu);
            uint8_t hi    = (uint8_t)((uimm >> 8u) & 0xFFu);
            uint32_t aidx = (uint32_t)a & 15u;
            uint32_t didx = (uint32_t)d & 15u;
            bool a_sym_ok     = (ins->width == 2u) && ctx->reg_sym_ok[aidx];
            const char *a_sym = ctx->reg_sym[aidx];
            int64_t a_soff    = ctx->reg_sym_off[aidx];
            if (ins->width == 1u) {
                if (d == a && lo == 1u) {
                    enc_inc_reg(ctx, d, false);
                } else if (d == a && lo == 0xFFu) {
                    enc_dec_reg(ctx, d, false);
                } else if (lo == 0u) {
                    emit_mov_byte(ctx, d, false, a, false);
                } else {
                    enc_mov_a_reg(ctx, a, false);
                    enc_alu_a_imm(ctx, MCS51_ALU_ADD, lo);
                    enc_mov_reg_a(ctx, d, false);
                }
                state_kill_reg(ctx, d);
                return true;
            }
            if (uimm == 0u) {
                if (d != a) {
                    emit_mov_byte(ctx, d, false, a, false);
                    emit_mov_byte(ctx, d, true,  a, true);
                    state_kill_reg(ctx, d);
                    if (a_sym_ok) {
                        ctx->reg_sym_ok[didx]  = true;
                        ctx->reg_sym[didx]     = a_sym;
                        ctx->reg_sym_off[didx] = a_soff;
                    }
                }
                return true;
            }
            if (d == a && uimm == 1u) {
                enc_inc_reg(ctx, d, false);
                enc_mov_a_reg(ctx, d, false);
                uint64_t jnz_skip = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
                enc_inc_reg(ctx, d, true);
                patch_rel8_here(ctx, jnz_skip);
            } else if (d == a && uimm == 0xFFFFu) {
                enc_mov_a_reg(ctx, d, false);
                uint64_t jnz_skip = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
                enc_dec_reg(ctx, d, true);
                patch_rel8_here(ctx, jnz_skip);
                enc_dec_reg(ctx, d, false);
            } else if (lo == 0u) {
                emit_mov_byte(ctx, d, false, a, false);
                enc_mov_a_reg(ctx, a, true);
                enc_alu_a_imm(ctx, MCS51_ALU_ADD, hi);
                enc_mov_reg_a(ctx, d, true);
            } else {
                enc_mov_a_reg(ctx, a, false);
                enc_alu_a_imm(ctx, MCS51_ALU_ADD, lo);
                enc_mov_reg_a(ctx, d, false);
                enc_mov_a_reg(ctx, a, true);
                enc_alu_a_imm(ctx, MCS51_ALU_ADDC, hi);
                enc_mov_reg_a(ctx, d, true);
            }
            state_kill_reg(ctx, d);
            if (a_sym_ok) {
                ctx->reg_sym_ok[didx]  = true;
                ctx->reg_sym[didx]     = a_sym;
                ctx->reg_sym_off[didx] = a_soff + (int64_t)simm;
            }
            return true;
        }

        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->op == MI_AVR_XOR && a == b) {
                enc_mov_reg_imm(ctx, d, false, 0u);
                if (ins->width == 2u) enc_mov_reg_imm(ctx, d, true, 0u);
                state_kill_reg(ctx, d);
                if (ins->width == 2u) {
                    uint32_t didx = (uint32_t)d & 15u;
                    ctx->reg_imm_ok[didx] = true;
                    ctx->reg_imm[didx]    = 0u;
                }
                return true;
            }
            uint8_t alu_a    = (ins->op == MI_AVR_AND) ? MCS51_ALU_ANL
                             : (ins->op == MI_AVR_OR)  ? MCS51_ALU_ORL : MCS51_ALU_XRL;
            uint8_t op_dir_a = (ins->op == MI_AVR_AND) ? 0x52u
                             : (ins->op == MI_AVR_OR)  ? 0x42u : 0x62u;
            if (d == a || d == b) {
                MPReg other = (d == a) ? b : a;
                enc_mov_a_reg(ctx, other, false);
                enc_logic_dir_a(ctx, op_dir_a, reg_iram_addr(d, false));
                if (ins->width == 2u) {
                    enc_mov_a_reg(ctx, other, true);
                    enc_logic_dir_a(ctx, op_dir_a, reg_iram_addr(d, true));
                }
            } else {
                enc_mov_a_reg(ctx, a, false);
                enc_alu_a_reg(ctx, alu_a, b, false);
                enc_mov_reg_a(ctx, d, false);
                if (ins->width == 2u) {
                    enc_mov_a_reg(ctx, a, true);
                    enc_alu_a_reg(ctx, alu_a, b, true);
                    enc_mov_reg_a(ctx, d, true);
                }
            }
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
            uint8_t lo   = (uint8_t)(imm & 0xFFu);
            uint8_t hi   = (uint8_t)((imm >> 8u) & 0xFFu);
            uint8_t alu_a      = (ins->op == MI_AVR_ANDI) ? MCS51_ALU_ANL
                               : (ins->op == MI_AVR_ORI)  ? MCS51_ALU_ORL : MCS51_ALU_XRL;
            uint8_t op_dir_imm = (ins->op == MI_AVR_ANDI) ? 0x53u
                               : (ins->op == MI_AVR_ORI)  ? 0x43u : 0x63u;
            uint32_t nb_bytes  = (ins->width == 1u) ? 1u : 2u;
            for (uint32_t bi = 0u; bi < nb_bytes; ++bi) {
                bool is_hi = (bi == 1u);
                uint8_t iv = is_hi ? hi : lo;
                if (ins->op == MI_AVR_ANDI) {
                    if (iv == 0x00u) {
                        enc_mov_reg_imm(ctx, d, is_hi, 0u);
                    } else if (iv == 0xFFu) {
                        emit_mov_byte(ctx, d, is_hi, a, is_hi);
                    } else if (d == a) {
                        enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, is_hi), iv);
                    } else {
                        enc_mov_a_reg(ctx, a, is_hi);
                        enc_alu_a_imm(ctx, MCS51_ALU_ANL, iv);
                        enc_mov_reg_a(ctx, d, is_hi);
                    }
                } else if (ins->op == MI_AVR_ORI) {
                    if (iv == 0xFFu) {
                        enc_mov_reg_imm(ctx, d, is_hi, 0xFFu);
                    } else if (iv == 0x00u) {
                        emit_mov_byte(ctx, d, is_hi, a, is_hi);
                    } else if (d == a) {
                        enc_logic_dir_imm(ctx, 0x43u, reg_iram_addr(d, is_hi), iv);
                    } else {
                        enc_mov_a_reg(ctx, a, is_hi);
                        enc_alu_a_imm(ctx, MCS51_ALU_ORL, iv);
                        enc_mov_reg_a(ctx, d, is_hi);
                    }
                } else {
                    if (iv == 0x00u) {
                        emit_mov_byte(ctx, d, is_hi, a, is_hi);
                    } else if (d == a) {
                        enc_logic_dir_imm(ctx, op_dir_imm, reg_iram_addr(d, is_hi), iv);
                    } else {
                        enc_mov_a_reg(ctx, a, is_hi);
                        enc_alu_a_imm(ctx, alu_a, iv);
                        enc_mov_reg_a(ctx, d, is_hi);
                    }
                }
            }
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (ins->width == 1u) {
                enc_mov_a_reg(ctx, a, false);
                enc_mov_dir_reg(ctx, I8051_SFR_B, b, false);
                enc_mul_ab(ctx);
                enc_mov_reg_a(ctx, d, false);
                state_kill_reg(ctx, d);
                return true;
            }
            /* Hardware 16x16->16 multiply using 3x MUL AB. */
            enc_mov_a_reg(ctx, a, false);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, false);
            enc_mul_ab(ctx);
            enc_mov_dir_a(ctx, I8051_T0);
            enc_mov_dir_dir(ctx, I8051_T1, I8051_SFR_B);

            enc_mov_a_reg(ctx, a, false);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, true);
            enc_mul_ab(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_T1);
            enc_mov_dir_a(ctx, I8051_T1);

            enc_mov_a_reg(ctx, a, true);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, false);
            enc_mul_ab(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_T1);
            enc_mov_reg_a(ctx, d, true);

            enc_mov_a_dir(ctx, I8051_T0);
            enc_mov_reg_a(ctx, d, false);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg a = ins->ops[2].u.preg, b = ins->ops[3].u.preg;
            /* Step 1: a_lo * b_lo -> T0:T1 */
            enc_mov_a_reg(ctx, a, false);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, false);
            enc_mul_ab(ctx);
            enc_mov_dir_a(ctx, I8051_T0);
            enc_mov_dir_dir(ctx, I8051_T1, I8051_SFR_B);
            /* Step 2: a_lo * b_hi -> add to T1, T2 = B + C */
            enc_mov_a_reg(ctx, a, false);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, true);
            enc_mul_ab(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_T1);
            enc_mov_dir_a(ctx, I8051_T1);
            enc_clr_a(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_ADDC, I8051_SFR_B);
            enc_mov_dir_a(ctx, I8051_T2);
            /* Step 3: a_hi * b_lo -> add to T1, B+C to T2, C to T3 */
            enc_mov_a_reg(ctx, a, true);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, false);
            enc_mul_ab(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_T1);
            enc_mov_dir_a(ctx, I8051_T1);
            enc_mov_a_dir(ctx, I8051_T2);
            enc_alu_a_dir(ctx, MCS51_ALU_ADDC, I8051_SFR_B);
            enc_mov_dir_a(ctx, I8051_T2);
            enc_clr_a(ctx);
            enc_alu_a_imm(ctx, MCS51_ALU_ADDC, 0u);
            enc_mov_dir_a(ctx, I8051_T3);
            /* Step 4: a_hi * b_hi -> add to T2:T3 */
            enc_mov_a_reg(ctx, a, true);
            enc_mov_dir_reg(ctx, I8051_SFR_B, b, true);
            enc_mul_ab(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_T2);
            enc_mov_dir_a(ctx, I8051_T2);
            enc_mov_a_dir(ctx, I8051_T3);
            enc_alu_a_dir(ctx, MCS51_ALU_ADDC, I8051_SFR_B);
            enc_mov_dir_a(ctx, I8051_T3);

            if (ins->is_signed) {
                /* If a < 0: T2:T3 -= b */
                enc_mov_a_reg(ctx, a, true);
                uint64_t jnb1 = enc_bit_rel8_fwd(ctx, MCS51_OP_JNB, I8051_BIT_ACC7);
                enc_clr_c(ctx);
                enc_mov_a_dir(ctx, I8051_T2);
                enc_alu_a_reg(ctx, MCS51_ALU_SUBB, b, false);
                enc_mov_dir_a(ctx, I8051_T2);
                enc_mov_a_dir(ctx, I8051_T3);
                enc_alu_a_reg(ctx, MCS51_ALU_SUBB, b, true);
                enc_mov_dir_a(ctx, I8051_T3);
                patch_rel8_here(ctx, jnb1);
                /* If b < 0: T2:T3 -= a */
                enc_mov_a_reg(ctx, b, true);
                uint64_t jnb2 = enc_bit_rel8_fwd(ctx, MCS51_OP_JNB, I8051_BIT_ACC7);
                enc_clr_c(ctx);
                enc_mov_a_dir(ctx, I8051_T2);
                enc_alu_a_reg(ctx, MCS51_ALU_SUBB, a, false);
                enc_mov_dir_a(ctx, I8051_T2);
                enc_mov_a_dir(ctx, I8051_T3);
                enc_alu_a_reg(ctx, MCS51_ALU_SUBB, a, true);
                enc_mov_dir_a(ctx, I8051_T3);
                patch_rel8_here(ctx, jnb2);
            }

            enc_mov_reg_dir(ctx, dlo, false, I8051_T0);
            enc_mov_reg_dir(ctx, dlo, true,  I8051_T1);
            enc_mov_reg_dir(ctx, dhi, false, I8051_T2);
            enc_mov_reg_dir(ctx, dhi, true,  I8051_T3);
            state_kill_reg(ctx, dlo);
            state_kill_reg(ctx, dhi);
            return true;
        }

        case MI_AVR_ADD32: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg alo = ins->ops[2].u.preg, ahi = ins->ops[3].u.preg;
            bool blo_imm   = (ins->ops[4].kind == MOP_IMM);
            bool bhi_imm   = (ins->ops[5].kind == MOP_IMM);
            uint16_t bv_lo = blo_imm ? (uint16_t)(ins->ops[4].u.imm & 0xFFFF) : 0u;
            uint16_t bv_hi = bhi_imm ? (uint16_t)(ins->ops[5].u.imm & 0xFFFF) : 0u;
            MPReg blo_r    = blo_imm ? I8051_R0 : ins->ops[4].u.preg;
            MPReg bhi_r    = bhi_imm ? I8051_R0 : ins->ops[5].u.preg;
            bool defer_dlo = (dlo == ahi || (!bhi_imm && dlo == bhi_r));

            /* Byte 0 */
            enc_mov_a_reg(ctx, alo, false);
            if (blo_imm) enc_alu_a_imm(ctx, MCS51_ALU_ADD, (uint8_t)(bv_lo & 0xFFu));
            else         enc_alu_a_reg(ctx, MCS51_ALU_ADD, blo_r, false);
            if (defer_dlo) enc_mov_dir_a(ctx, I8051_T0);
            else           enc_mov_reg_a(ctx, dlo, false);

            /* Byte 1 */
            enc_mov_a_reg(ctx, alo, true);
            if (blo_imm) enc_alu_a_imm(ctx, MCS51_ALU_ADDC, (uint8_t)((bv_lo >> 8u) & 0xFFu));
            else         enc_alu_a_reg(ctx, MCS51_ALU_ADDC, blo_r, true);
            if (defer_dlo) enc_mov_dir_a(ctx, I8051_T1);
            else           enc_mov_reg_a(ctx, dlo, true);

            /* Byte 2 */
            enc_mov_a_reg(ctx, ahi, false);
            if (bhi_imm) enc_alu_a_imm(ctx, MCS51_ALU_ADDC, (uint8_t)(bv_hi & 0xFFu));
            else         enc_alu_a_reg(ctx, MCS51_ALU_ADDC, bhi_r, false);
            enc_mov_reg_a(ctx, dhi, false);

            /* Byte 3 */
            enc_mov_a_reg(ctx, ahi, true);
            if (bhi_imm) enc_alu_a_imm(ctx, MCS51_ALU_ADDC, (uint8_t)((bv_hi >> 8u) & 0xFFu));
            else         enc_alu_a_reg(ctx, MCS51_ALU_ADDC, bhi_r, true);
            enc_mov_reg_a(ctx, dhi, true);

            if (defer_dlo) {
                enc_mov_reg_dir(ctx, dlo, false, I8051_T0);
                enc_mov_reg_dir(ctx, dlo, true,  I8051_T1);
            }
            state_kill_reg(ctx, dlo);
            state_kill_reg(ctx, dhi);
            return true;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint8_t w  = ins->width;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (s == 0u) {
                emit_mov_byte(ctx, d, false, a, false);
                if (w == 2u) emit_mov_byte(ctx, d, true, a, true);
                if (d != a) state_kill_reg(ctx, d);
                return true;
            }
            if (w == 1u) {
                enc_mov_a_reg(ctx, a, false);
                if (ins->op == MI_AVR_SHLI) {
                    if (s >= 4u) {
                        enc_swap_a(ctx);
                        enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0xF0u);
                        s -= 4u;
                    }
                    for (uint32_t k = 0u; k < s; ++k) enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                } else if (ins->op == MI_AVR_SHRI) {
                    if (s >= 4u) {
                        enc_swap_a(ctx);
                        enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0x0Fu);
                        s -= 4u;
                    }
                    for (uint32_t k = 0u; k < s; ++k) {
                        enc_clr_c(ctx);
                        enc_rrc_a(ctx);
                    }
                } else {
                    if (s == 7u) {
                        enc_rlc_a(ctx);
                        enc_alu_a_dir(ctx, MCS51_ALU_SUBB, I8051_SFR_ACC);
                    } else {
                        for (uint32_t k = 0u; k < s; ++k) {
                            enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                            enc_rrc_a(ctx);
                        }
                    }
                }
                enc_mov_reg_a(ctx, d, false);
                state_kill_reg(ctx, d);
                return true;
            }

            /* 16-bit constant shifts */
            if (s == 1u) {
                if (ins->op == MI_AVR_SHLI) {
                    enc_mov_a_reg(ctx, a, false);
                    enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, false);
                    enc_mov_a_reg(ctx, a, true);
                    enc_rlc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                } else if (ins->op == MI_AVR_SHRI) {
                    enc_clr_c(ctx);
                    enc_mov_a_reg(ctx, a, true);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_a_reg(ctx, a, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                } else {
                    enc_mov_a_reg(ctx, a, true);
                    enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_a_reg(ctx, a, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                }
                state_kill_reg(ctx, d);
                return true;
            }
            if (s == 7u && ins->op == MI_AVR_SHLI) {
                enc_mov_a_reg(ctx, a, true);
                enc_rrc_a(ctx);
                enc_mov_a_reg(ctx, a, false);
                enc_rrc_a(ctx);
                enc_mov_reg_a(ctx, d, true);
                enc_clr_a(ctx);
                enc_rrc_a(ctx);
                enc_mov_reg_a(ctx, d, false);
                state_kill_reg(ctx, d);
                return true;
            }
            if (s == 7u && ins->op == MI_AVR_SHRI) {
                enc_mov_a_reg(ctx, a, false);
                enc_rlc_a(ctx);
                enc_mov_a_reg(ctx, a, true);
                enc_rlc_a(ctx);
                enc_mov_reg_a(ctx, d, false);
                enc_clr_a(ctx);
                enc_rlc_a(ctx);
                enc_mov_reg_a(ctx, d, true);
                state_kill_reg(ctx, d);
                return true;
            }
            if (s == 6u && ins->op == MI_AVR_SHLI) {
                enc_mov_a_reg(ctx, a, true);
                enc_rr_a(ctx);
                enc_rr_a(ctx);
                enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0xC0u);
                enc_mov_dir_a(ctx, I8051_SFR_B);
                enc_mov_a_reg(ctx, a, false);
                enc_rr_a(ctx);
                enc_rr_a(ctx);
                enc_mov_reg_a(ctx, d, false);
                enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0x3Fu);
                enc_alu_a_dir(ctx, MCS51_ALU_ORL, I8051_SFR_B);
                enc_mov_reg_a(ctx, d, true);
                enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, false), 0xC0u);
                state_kill_reg(ctx, d);
                return true;
            }
            if (s == 6u && ins->op == MI_AVR_SHRI) {
                enc_mov_a_reg(ctx, a, false);
                enc_rl_a(ctx);
                enc_rl_a(ctx);
                enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0x03u);
                enc_mov_dir_a(ctx, I8051_SFR_B);
                enc_mov_a_reg(ctx, a, true);
                enc_rl_a(ctx);
                enc_rl_a(ctx);
                enc_mov_reg_a(ctx, d, true);
                enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0xFCu);
                enc_alu_a_dir(ctx, MCS51_ALU_ORL, I8051_SFR_B);
                enc_mov_reg_a(ctx, d, false);
                enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, true), 0x03u);
                state_kill_reg(ctx, d);
                return true;
            }
            if (s == 8u) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_mov_byte(ctx, d, true, a, false);
                    enc_mov_reg_imm(ctx, d, false, 0u);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_mov_byte(ctx, d, false, a, true);
                    enc_mov_reg_imm(ctx, d, true, 0u);
                } else {
                    enc_mov_a_reg(ctx, a, true);
                    enc_mov_reg_a(ctx, d, false);
                    enc_rlc_a(ctx);
                    enc_alu_a_dir(ctx, MCS51_ALU_SUBB, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, true);
                }
                state_kill_reg(ctx, d);
                return true;
            }
            if (s == 15u) {
                if (ins->op == MI_AVR_SARI) {
                    enc_mov_a_reg(ctx, a, true);
                    enc_rlc_a(ctx);
                    enc_alu_a_dir(ctx, MCS51_ALU_SUBB, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, false);
                    enc_mov_reg_a(ctx, d, true);
                    state_kill_reg(ctx, d);
                    return true;
                }
                if (ins->op == MI_AVR_SHRI) {
                    enc_mov_a_reg(ctx, a, true);
                    enc_rlc_a(ctx);
                    enc_clr_a(ctx);
                    enc_rlc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                    enc_mov_reg_imm(ctx, d, true, 0u);
                    state_kill_reg(ctx, d);
                    return true;
                }
                if (ins->op == MI_AVR_SHLI) {
                    enc_mov_a_reg(ctx, a, false);
                    enc_rrc_a(ctx);
                    enc_clr_a(ctx);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_reg_imm(ctx, d, false, 0u);
                    state_kill_reg(ctx, d);
                    return true;
                }
            }
            if (s > 8u) {
                uint32_t r = s - 8u;
                if (ins->op == MI_AVR_SHLI) {
                    enc_mov_a_reg(ctx, a, false);
                    if (r >= 4u) {
                        enc_swap_a(ctx);
                        enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0xF0u);
                        r -= 4u;
                    }
                    for (uint32_t k = 0u; k < r; ++k) enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_reg_imm(ctx, d, false, 0u);
                } else if (ins->op == MI_AVR_SHRI) {
                    enc_mov_a_reg(ctx, a, true);
                    if (r >= 4u) {
                        enc_swap_a(ctx);
                        enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0x0Fu);
                        r -= 4u;
                    }
                    for (uint32_t k = 0u; k < r; ++k) {
                        enc_clr_c(ctx);
                        enc_rrc_a(ctx);
                    }
                    enc_mov_reg_a(ctx, d, false);
                    enc_mov_reg_imm(ctx, d, true, 0u);
                } else {
                    enc_mov_a_reg(ctx, a, true);
                    for (uint32_t k = 0u; k < r; ++k) {
                        enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                        enc_rrc_a(ctx);
                    }
                    enc_mov_reg_a(ctx, d, false);
                    enc_rlc_a(ctx);
                    enc_alu_a_dir(ctx, MCS51_ALU_SUBB, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, true);
                }
                state_kill_reg(ctx, d);
                return true;
            }

            /* 2 <= s <= 7 on 16-bit */
            if ((s == 4u || s == 5u) && (ins->op == MI_AVR_SHLI || ins->op == MI_AVR_SHRI)) {
                if (ins->op == MI_AVR_SHLI) {
                    enc_mov_a_reg(ctx, a, true);
                    enc_swap_a(ctx);
                    enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0xF0u);
                    enc_mov_dir_a(ctx, I8051_SFR_B);
                    enc_mov_a_reg(ctx, a, false);
                    enc_swap_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                    enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0x0Fu);
                    enc_alu_a_dir(ctx, MCS51_ALU_ORL, I8051_SFR_B);
                    enc_mov_reg_a(ctx, d, true);
                    enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, false), 0xF0u);
                    if (s == 5u) {
                        enc_mov_a_reg(ctx, d, false);
                        enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                        enc_mov_reg_a(ctx, d, false);
                        enc_mov_a_reg(ctx, d, true);
                        enc_rlc_a(ctx);
                        enc_mov_reg_a(ctx, d, true);
                    }
                } else {
                    enc_mov_a_reg(ctx, a, false);
                    enc_swap_a(ctx);
                    enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0x0Fu);
                    enc_mov_dir_a(ctx, I8051_SFR_B);
                    enc_mov_a_reg(ctx, a, true);
                    enc_swap_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_alu_a_imm(ctx, MCS51_ALU_ANL, 0xF0u);
                    enc_alu_a_dir(ctx, MCS51_ALU_ORL, I8051_SFR_B);
                    enc_mov_reg_a(ctx, d, false);
                    enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, true), 0x0Fu);
                    if (s == 5u) {
                        enc_clr_c(ctx);
                        enc_mov_a_reg(ctx, d, true);
                        enc_rrc_a(ctx);
                        enc_mov_reg_a(ctx, d, true);
                        enc_mov_a_reg(ctx, d, false);
                        enc_rrc_a(ctx);
                        enc_mov_reg_a(ctx, d, false);
                    }
                }
                state_kill_reg(ctx, d);
                return true;
            }

            if (s <= 3u) {
                for (uint32_t k = 0u; k < s; ++k) {
                    MPReg src = (k == 0u) ? a : d;
                    if (ins->op == MI_AVR_SHLI) {
                        enc_mov_a_reg(ctx, src, false);
                        enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                        enc_mov_reg_a(ctx, d, false);
                        enc_mov_a_reg(ctx, src, true);
                        enc_rlc_a(ctx);
                        enc_mov_reg_a(ctx, d, true);
                    } else if (ins->op == MI_AVR_SHRI) {
                        enc_clr_c(ctx);
                        enc_mov_a_reg(ctx, src, true);
                        enc_rrc_a(ctx);
                        enc_mov_reg_a(ctx, d, true);
                        enc_mov_a_reg(ctx, src, false);
                        enc_rrc_a(ctx);
                        enc_mov_reg_a(ctx, d, false);
                    } else {
                        enc_mov_a_reg(ctx, src, true);
                        enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                        enc_rrc_a(ctx);
                        enc_mov_reg_a(ctx, d, true);
                        enc_mov_a_reg(ctx, src, false);
                        enc_rrc_a(ctx);
                        enc_mov_reg_a(ctx, d, false);
                    }
                }
            } else {
                if (d != a) {
                    emit_mov_byte(ctx, d, false, a, false);
                    emit_mov_byte(ctx, d, true,  a, true);
                }
                enc_mov_dir_imm(ctx, I8051_T0, (uint8_t)s);
                uint64_t loop_pos = cur_pos(ctx);
                if (ins->op == MI_AVR_SHLI) {
                    enc_mov_a_reg(ctx, d, false);
                    enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, false);
                    enc_mov_a_reg(ctx, d, true);
                    enc_rlc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                } else if (ins->op == MI_AVR_SHRI) {
                    enc_clr_c(ctx);
                    enc_mov_a_reg(ctx, d, true);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_a_reg(ctx, d, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                } else {
                    enc_mov_a_reg(ctx, d, true);
                    enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_a_reg(ctx, d, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                }
                enc_djnz_dir_bwd(ctx, I8051_T0, loop_pos);
            }
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, cnt = ins->ops[2].u.preg;
            uint8_t w = ins->width;
            enc_mov_a_reg(ctx, cnt, false);
            enc_alu_a_imm(ctx, MCS51_ALU_ANL, (w == 1u) ? 7u : 15u);
            enc_mov_dir_a(ctx, I8051_T0);
            if (d != a) {
                emit_mov_byte(ctx, d, false, a, false);
                if (w == 2u) emit_mov_byte(ctx, d, true, a, true);
            }
            enc_mov_a_dir(ctx, I8051_T0);
            uint64_t jz_done = enc_rel8_fwd(ctx, MCS51_OP_JZ);
            uint64_t loop_pos = cur_pos(ctx);
            if (w == 1u) {
                if (ins->op == MI_AVR_SHL) {
                    enc_mov_a_reg(ctx, d, false);
                    enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, false);
                } else if (ins->op == MI_AVR_SHR) {
                    enc_clr_c(ctx);
                    enc_mov_a_reg(ctx, d, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                } else {
                    enc_mov_a_reg(ctx, d, false);
                    enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                }
            } else {
                if (ins->op == MI_AVR_SHL) {
                    enc_mov_a_reg(ctx, d, false);
                    enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                    enc_mov_reg_a(ctx, d, false);
                    enc_mov_a_reg(ctx, d, true);
                    enc_rlc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                } else if (ins->op == MI_AVR_SHR) {
                    enc_clr_c(ctx);
                    enc_mov_a_reg(ctx, d, true);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_a_reg(ctx, d, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                } else {
                    enc_mov_a_reg(ctx, d, true);
                    enc_mov_c_bit(ctx, I8051_BIT_ACC7);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, true);
                    enc_mov_a_reg(ctx, d, false);
                    enc_rrc_a(ctx);
                    enc_mov_reg_a(ctx, d, false);
                }
            }
            enc_djnz_dir_bwd(ctx, I8051_T0, loop_pos);
            patch_rel8_here(ctx, jz_done);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            emit_mov_byte(ctx, d, false, a, false);
            enc_mov_reg_imm(ctx, d, true, 0u);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            enc_mov_a_reg(ctx, a, false);
            if (d != a) enc_mov_reg_a(ctx, d, false);
            enc_rlc_a(ctx);
            enc_alu_a_dir(ctx, MCS51_ALU_SUBB, I8051_SFR_ACC);
            enc_mov_reg_a(ctx, d, true);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_CMP_SET:
            emit_cmp_set(ctx, ins->width, ins->ops[0].u.preg,
                         ins->ops[1].u.preg, &ins->ops[2], ins->ops[3].u.cond);
            state_kill_reg(ctx, ins->ops[0].u.preg);
            return true;

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            if ((ins->aux_id & 0x10u) != 0u) {
                MPReg base = ins->ops[1].u.preg;
                uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
                uint32_t akind = (ins->aux_id >> 1u) & 7u;
                bool apply_on_nc = ((ins->aux_id & 1u) != 0u);
                uint8_t op_dir_imm = (akind == 1u) ? 0x63u : (akind == 2u) ? 0x43u : 0x53u;

                enc_mov_a_reg(ctx, base, false);
                enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
                enc_mov_reg_a(ctx, d, false);
                enc_mov_a_reg(ctx, base, true);
                enc_rlc_a(ctx);
                enc_mov_reg_a(ctx, d, true);
                uint64_t j_done = enc_rel8_fwd(ctx, apply_on_nc ? MCS51_OP_JC : MCS51_OP_JNC);

                uint8_t lo = (uint8_t)(imm & 0xFFu);
                uint8_t hi = (uint8_t)((imm >> 8u) & 0xFFu);
                if (akind == 3u) {
                    if (lo == 0u) enc_mov_reg_imm(ctx, d, false, 0u);
                    else if (lo != 0xFFu) enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, false), lo);
                    if (hi == 0u) enc_mov_reg_imm(ctx, d, true, 0u);
                    else if (hi != 0xFFu) enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, true), hi);
                } else {
                    if (lo != 0u) enc_logic_dir_imm(ctx, op_dir_imm, reg_iram_addr(d, false), lo);
                    if (hi != 0u) enc_logic_dir_imm(ctx, op_dir_imm, reg_iram_addr(d, true),  hi);
                }
                patch_rel8_here(ctx, j_done);
                state_kill_reg(ctx, d);
                return true;
            }
            MPReg cond = ins->ops[1].u.preg;
            if (ins->aux_id != 0u) {
                MPReg base = ins->ops[2].u.preg;
                uint16_t imm = (uint16_t)(ins->ops[3].u.imm & 0xFFFF);
                uint32_t akind = ins->aux_id >> 1u;
                bool apply_on_zero = ((ins->aux_id & 1u) != 0u);
                uint8_t op_dir_imm = (akind == 1u) ? 0x63u : (akind == 2u) ? 0x43u : 0x53u;

                enc_mov_a_reg(ctx, cond, false);
                if (d != base) {
                    emit_mov_byte(ctx, d, false, base, false);
                    if (ins->width == 2u) emit_mov_byte(ctx, d, true, base, true);
                }
                uint64_t j_done = enc_rel8_fwd(ctx, apply_on_zero ? MCS51_OP_JNZ : MCS51_OP_JZ);
                uint8_t lo = (uint8_t)(imm & 0xFFu);
                uint8_t hi = (uint8_t)((imm >> 8u) & 0xFFu);
                if (akind == 3u) {
                    if (lo == 0u) enc_mov_reg_imm(ctx, d, false, 0u);
                    else if (lo != 0xFFu) enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, false), lo);
                    if (ins->width == 2u) {
                        if (hi == 0u) enc_mov_reg_imm(ctx, d, true, 0u);
                        else if (hi != 0xFFu) enc_logic_dir_imm(ctx, 0x53u, reg_iram_addr(d, true), hi);
                    }
                } else {
                    if (lo != 0u) enc_logic_dir_imm(ctx, op_dir_imm, reg_iram_addr(d, false), lo);
                    if (ins->width == 2u && hi != 0u) {
                        enc_logic_dir_imm(ctx, op_dir_imm, reg_iram_addr(d, true), hi);
                    }
                }
                patch_rel8_here(ctx, j_done);
                state_kill_reg(ctx, d);
                return true;
            }

            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (d == tv && d == fv) return true;
            enc_mov_a_reg(ctx, cond, false);
            if (d == fv) {
                uint64_t jz_done = enc_rel8_fwd(ctx, MCS51_OP_JZ);
                emit_mov_byte(ctx, d, false, tv, false);
                if (ins->width == 2u) emit_mov_byte(ctx, d, true, tv, true);
                patch_rel8_here(ctx, jz_done);
                state_kill_reg(ctx, d);
                return true;
            }
            if (d == tv) {
                uint64_t jnz_done = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
                emit_mov_byte(ctx, d, false, fv, false);
                if (ins->width == 2u) emit_mov_byte(ctx, d, true, fv, true);
                patch_rel8_here(ctx, jnz_done);
                state_kill_reg(ctx, d);
                return true;
            }
            uint64_t jz_f = enc_rel8_fwd(ctx, MCS51_OP_JZ);
            emit_mov_byte(ctx, d, false, tv, false);
            if (ins->width == 2u) emit_mov_byte(ctx, d, true, tv, true);
            uint64_t sjmp_d = enc_rel8_fwd(ctx, MCS51_OP_SJMP);
            patch_rel8_here(ctx, jz_f);
            emit_mov_byte(ctx, d, false, fv, false);
            if (ins->width == 2u) emit_mov_byte(ctx, d, true, fv, true);
            patch_rel8_here(ctx, sjmp_d);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            enc_push_dir(ctx, I8051_SFR_IE);
            enc_clr_bit(ctx, I8051_BIT_EA);
            emit_load_dptr(ctx, p, 0);
            enc_movx_a_dptr(ctx);
            enc_mov_reg_a(ctx, d, false);
            if (ins->width == 1u) {
                enc_mov_reg_imm(ctx, d, true, 0u);
            } else {
                enc_inc_dptr(ctx);
                enc_movx_a_dptr(ctx);
                enc_mov_reg_a(ctx, d, true);
                dptr_advance_1(ctx);
            }
            enc_pop_dir(ctx, I8051_SFR_IE);
            state_kill_reg(ctx, d);
            return true;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg v = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            enc_push_dir(ctx, I8051_SFR_IE);
            enc_clr_bit(ctx, I8051_BIT_EA);
            emit_load_dptr(ctx, p, 0);
            enc_mov_a_reg(ctx, v, false);
            enc_movx_dptr_a(ctx);
            if (ins->width == 2u) {
                enc_inc_dptr(ctx);
                enc_mov_a_reg(ctx, v, true);
                enc_movx_dptr_a(ctx);
                dptr_advance_1(ctx);
            }
            enc_pop_dir(ctx, I8051_SFR_IE);
            return true;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            state_reset_all(ctx);
            enc_push_dir(ctx, I8051_SFR_IE);
            enc_clr_bit(ctx, I8051_BIT_EA);
            emit_load_dptr(ctx, p, 0);
            enc_movx_a_dptr(ctx);
            enc_mov_reg_a(ctx, d, false);
            if (ins->width == 1u) {
                enc_mov_reg_imm(ctx, d, true, 0u);
                if (rop == PIR_RMW_XCHG) {
                    enc_mov_a_reg(ctx, v, false);
                } else {
                    if (rop == PIR_RMW_SUB) enc_clr_c(ctx);
                    uint8_t alu_op = (rop == PIR_RMW_ADD) ? MCS51_ALU_ADD
                                   : (rop == PIR_RMW_SUB) ? MCS51_ALU_SUBB
                                   : (rop == PIR_RMW_AND) ? MCS51_ALU_ANL
                                   : (rop == PIR_RMW_OR)  ? MCS51_ALU_ORL : MCS51_ALU_XRL;
                    enc_alu_a_reg(ctx, alu_op, v, false);
                }
                enc_movx_dptr_a(ctx);
                enc_pop_dir(ctx, I8051_SFR_IE);
                state_reset_all(ctx);
                return true;
            }
            enc_inc_dptr(ctx);
            enc_movx_a_dptr(ctx);
            enc_mov_reg_a(ctx, d, true);
            dptr_advance_1(ctx);
            if (rop == PIR_RMW_XCHG) {
                enc_mov_dir_dir(ctx, I8051_T0, reg_iram_addr(v, false));
                enc_mov_dir_dir(ctx, I8051_T1, reg_iram_addr(v, true));
            } else {
                uint8_t alu_lo = (rop == PIR_RMW_ADD) ? MCS51_ALU_ADD
                               : (rop == PIR_RMW_SUB) ? MCS51_ALU_SUBB
                               : (rop == PIR_RMW_AND) ? MCS51_ALU_ANL
                               : (rop == PIR_RMW_OR)  ? MCS51_ALU_ORL : MCS51_ALU_XRL;
                uint8_t alu_hi = (rop == PIR_RMW_ADD) ? MCS51_ALU_ADDC : alu_lo;
                if (rop == PIR_RMW_SUB) enc_clr_c(ctx);
                enc_mov_a_reg(ctx, d, false);
                enc_alu_a_reg(ctx, alu_lo, v, false);
                enc_mov_dir_a(ctx, I8051_T0);
                enc_mov_a_reg(ctx, d, true);
                enc_alu_a_reg(ctx, alu_hi, v, true);
                enc_mov_dir_a(ctx, I8051_T1);
            }
            state_reset_all(ctx);
            emit_load_dptr(ctx, p, 0);
            enc_mov_a_dir(ctx, I8051_T0);
            enc_movx_dptr_a(ctx);
            enc_inc_dptr(ctx);
            enc_mov_a_dir(ctx, I8051_T1);
            enc_movx_dptr_a(ctx);
            enc_pop_dir(ctx, I8051_SFR_IE);
            state_reset_all(ctx);
            return true;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            state_reset_all(ctx);
            enc_push_dir(ctx, I8051_SFR_IE);
            enc_clr_bit(ctx, I8051_BIT_EA);
            emit_load_dptr(ctx, p, 0);
            enc_movx_a_dptr(ctx);
            enc_mov_reg_a(ctx, d_old, false);
            uint64_t jnz_f1 = 0u;
            uint64_t jnz_f2 = 0u;
            bool has_f2 = false;
            if (ins->width == 1u) {
                enc_mov_reg_imm(ctx, d_old, true, 0u);
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, exp, false);
                jnz_f1 = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
                enc_mov_a_reg(ctx, des, false);
                enc_movx_dptr_a(ctx);
            } else {
                enc_inc_dptr(ctx);
                enc_movx_a_dptr(ctx);
                enc_mov_reg_a(ctx, d_old, true);
                enc_mov_a_reg(ctx, d_old, false);
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, exp, false);
                jnz_f1 = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
                enc_mov_a_reg(ctx, d_old, true);
                enc_alu_a_reg(ctx, MCS51_ALU_XRL, exp, true);
                jnz_f2 = enc_rel8_fwd(ctx, MCS51_OP_JNZ);
                has_f2 = true;
                state_reset_all(ctx);
                emit_load_dptr(ctx, p, 0);
                enc_mov_a_reg(ctx, des, false);
                enc_movx_dptr_a(ctx);
                enc_inc_dptr(ctx);
                enc_mov_a_reg(ctx, des, true);
                enc_movx_dptr_a(ctx);
            }
            enc_mov_reg_imm(ctx, d_ok, false, 1u);
            enc_mov_reg_imm(ctx, d_ok, true,  0u);
            uint64_t sjmp_d = enc_rel8_fwd(ctx, MCS51_OP_SJMP);
            patch_rel8_here(ctx, jnz_f1);
            if (has_f2) patch_rel8_here(ctx, jnz_f2);
            enc_mov_reg_imm(ctx, d_ok, false, 0u);
            enc_mov_reg_imm(ctx, d_ok, true,  0u);
            patch_rel8_here(ctx, sjmp_d);
            enc_pop_dir(ctx, I8051_SFR_IE);
            state_reset_all(ctx);
            return true;
        }

        case MI_AVR_JMP:
            emit_jmp_blk(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            MPReg r = ins->ops[0].u.preg;
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            enc_mov_a_reg(ctx, r, false);
            if (ins->width == 2u) enc_alu_a_reg(ctx, MCS51_ALU_ORL, r, true);
            emit_cond_blk(ctx,
                          (ins->op == MI_AVR_BR_NZ) ? MCS51_OP_JNZ : MCS51_OP_JZ,
                          (ins->op == MI_AVR_BR_NZ) ? MCS51_OP_JZ  : MCS51_OP_JNZ,
                          tb);
            return true;
        }

        case MI_AVR_BR_CMP:
            emit_cmp_br(ctx, ins->width, ins->ops[0].u.preg, &ins->ops[1],
                        ins->ops[2].u.cond, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;

        case MI_AVR_CALL:
            enc_lcall_sym(ctx, ins->ops[0].u.sym.name);
            state_reset_all(ctx);
            return true;

        case MI_AVR_ICALL: {
            MPReg fn_r = ins->ops[0].u.preg;
            enc_mov_dir_reg(ctx, I8051_SFR_DPL, fn_r, false);
            enc_mov_dir_reg(ctx, I8051_SFR_DPH, fn_r, true);
            enc_lcall_sym(ctx, "__i8051_icall");
            state_reset_all(ctx);
            return true;
        }

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            if (ins->width == 2u) {
                enc_mov_a_reg(ctx, idx, true);
                emit_cond_blk(ctx, MCS51_OP_JNZ, MCS51_OP_JZ, def_b);
            }
            enc_clr_c(ctx);
            enc_mov_a_reg(ctx, idx, false);
            enc_alu_a_imm(ctx, MCS51_ALU_SUBB, (uint8_t)(jt->num_entries & 0xFFu));
            emit_cond_blk(ctx, MCS51_OP_JNC, MCS51_OP_JC, def_b);
            /* A = idx * 3 via B = idx; A = idx + idx + B */
            enc_mov_a_reg(ctx, idx, false);
            enc_mov_dir_a(ctx, I8051_SFR_B);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_ACC);
            enc_alu_a_dir(ctx, MCS51_ALU_ADD, I8051_SFR_B);
            /* MOV DPTR, #jt_pos (3B) + JMP @A+DPTR (1B) => table starts at dptr_pos + 4 */
            uint64_t dptr_pos = cur_pos(ctx);
            emit_u8(ctx, 0x90u);
            uint64_t addr_pos = cur_pos(ctx);
            emit_u8(ctx, 0x00u);
            emit_u8(ctx, 0x00u);
            add_fixup(ctx, I8051_FIX_ABS16_BE_OFF, addr_pos, 0u,
                      (int64_t)((dptr_pos + 4u) - ctx->fn_start));
            enc_jmp_a_dptr(ctx);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                enc_ljmp_blk(ctx, redir_blk(ctx, jt->targets[k]));
            }
            state_reset_all(ctx);
            return true;
        }

        case MI_AVR_RET:
            enc_ret(ctx);
            return true;

        case MI_AVR_TRAP:
            enc_trap(ctx);
            return true;

        default:
            fprintf(stderr, "i8051_encode: unsupported MIR opcode %u\n", (unsigned)ins->op);
            ctx->encode_err = true;
            return false;
    }
}

/* =========================================================================
 * Upper-Bound Byte Estimator (Parity with i8051_asm.c)
 * ========================================================================= */

static uint32_t i8051_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_RET:
        case MI_AVR_TRAP:        return 1u;
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 3u;
        case MI_AVR_PUSH:
        case MI_AVR_POP:         return 4u;
        case MI_AVR_LI:
        case MI_AVR_MOV:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_SYM_ADDR:    return 6u;
        case MI_AVR_ZEXT8:       return 6u;
        case MI_AVR_SEXT8:       return 9u;
        case MI_AVR_ICALL:       return 9u;
        case MI_AVR_ADJ_SP:      return 12u;
        case MI_AVR_LD: {
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t dptr_b = (disp == 0) ? 6u : 12u;
            return dptr_b + ((ins->width == 1u) ? 6u : 7u);
        }
        case MI_AVR_ST: {
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            uint32_t dptr_b = (disp == 0) ? 6u : 12u;
            return dptr_b + ((ins->width == 1u) ? 3u : 7u);
        }
        case MI_AVR_ADD:         return (ins->width == 1u) ? 6u : 12u;
        case MI_AVR_SUB:         return (ins->width == 1u) ? 7u : 13u;
        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t uimm = (uint16_t)(int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) return (d == a && (uimm == 1u || (uimm & 0xFFu) == 0xFFu)) ? 2u : 6u;
            if (d == a && (uimm == 1u || uimm == 0xFFFFu)) return 8u;
            return 12u;
        }
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            uint32_t pb = (d == a || d == b) ? 4u : 6u;
            return (ins->width == 1u) ? pb : (pb * 2u);
        }
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return (ins->width == 1u) ? 6u : 12u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return (ins->width == 1u) ? 7u : 9u;
        case MI_AVR_BR_CMP: {
            MCond cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0 &&
                (cc == MCOND_LT || cc == MCOND_GE)) return 8u;
            if (ins->width == 1u) {
                return (cc == MCOND_LT || cc == MCOND_GE || cc == MCOND_GT || cc == MCOND_LE) ? 18u : 11u;
            }
            if (cc == MCOND_CC || cc == MCOND_CS || cc == MCOND_HI || cc == MCOND_LS) return 15u;
            if (cc == MCOND_EQ || cc == MCOND_NE) return 18u;
            return 28u;
        }
        case MI_AVR_CMP_SET:     return 34u;
        case MI_AVR_SELECT:      return (ins->aux_id != 0u) ? 20u : 24u;
        case MI_AVR_MUL:         return (ins->width == 1u) ? 8u : 40u;
        case MI_AVR_MUL_WIDE:    return 140u;
        case MI_AVR_ADD32:       return 32u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint8_t w  = ins->width;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & ((w == 1u) ? 7u : 15u);
            if (w == 1u) return (ins->op == MI_AVR_SARI) ? 24u : 14u;
            if (s == 0u || s == 8u) return 10u;
            if (s == 1u) return 12u;
            if (s == 7u && ins->op != MI_AVR_SARI) return 12u;
            if (s == 6u && ins->op != MI_AVR_SARI) return 24u;
            if (s == 4u && ins->op != MI_AVR_SARI) return 22u;
            if (s == 5u && ins->op != MI_AVR_SARI) return 34u;
            if (s == 15u) return 18u;
            if (s > 8u) return (ins->op == MI_AVR_SARI) ? 28u : 18u;
            return 40u;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 48u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 28u;
        case MI_AVR_ATOMIC_RMW:  return 68u;
        case MI_AVR_ATOMIC_CAS:  return 80u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 32u + nent * 3u;
        }
        default:                 return 32u;
    }
}

/* =========================================================================
 * Function & Module Emitter Vtable
 * ========================================================================= */

static PirObjSymBind i8051_bind(PirLinkage l) {
    switch ((unsigned)l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
        default:                return PIR_SYM_LOCAL;
    }
}

static bool i8051_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    I8051EncCtx *ctx = (I8051EncCtx *)em->ctx;
    uint32_t tsec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    ctx->obj->secs[tsec].align = 1u;
    return true;
}

static bool i8051_emit_blocks_pass(I8051EncCtx *ctx, const MFunc *mf,
                                   const bool *blk_skip, uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb && !ctx->encode_err; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk      = b;
        actual_blk_off[b] = cur_pos(ctx);
        state_reset_all(ctx);

        uint32_t next_b = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) {
                next_b = nb_i;
                break;
            }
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

        bool invert_br     = false;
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
                        invert_br     = true;
                        inv_tgt_blk   = f_b;
                        skip_last_jmp = true;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < n && !ctx->encode_err; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (skip_last_jmp && j == last_idx) continue;

            if (invert_br && j == prev_idx) {
                if (ins->op == MI_AVR_BR_CMP) {
                    emit_cmp_br(ctx, ins->width, ins->ops[0].u.preg, &ins->ops[1],
                                pir_asm_invert_cond(ins->ops[2].u.cond), inv_tgt_blk);
                    continue;
                }
                if (ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) {
                    MPReg r = ins->ops[0].u.preg;
                    enc_mov_a_reg(ctx, r, false);
                    if (ins->width == 2u) enc_alu_a_reg(ctx, MCS51_ALU_ORL, r, true);
                    emit_cond_blk(ctx,
                                  (ins->op == MI_AVR_BR_NZ) ? MCS51_OP_JZ  : MCS51_OP_JNZ,
                                  (ins->op == MI_AVR_BR_NZ) ? MCS51_OP_JNZ : MCS51_OP_JZ,
                                  inv_tgt_blk);
                    continue;
                }
            }

            /* Fused ADD(w=2) rT, a, b + LD dst, [rT + 0] (exact parity with i8051_asm.c). */
            if (ins->op == MI_AVR_ADD && ins->width == 2u) {
                uint32_t nj = j + 1u;
                while (nj < n && blk->insts.data[nj].op == MI_NOP) nj++;
                if (nj < n && !(skip_last_jmp && nj == last_idx) &&
                    blk->insts.data[nj].op == MI_AVR_LD) {
                    const MInst *ld = &blk->insts.data[nj];
                    MPReg rT   = ins->ops[0].u.preg;
                    MPReg ldst = ld->ops[0].u.preg;
                    if (ld->ops[1].u.preg == rT && (int16_t)ld->ops[2].u.imm == 0) {
                        MPReg a = ins->ops[1].u.preg, b_r = ins->ops[2].u.preg;
                        if (ldst == rT) {
                            enc_mov_a_reg(ctx, a, false);
                            enc_alu_a_reg(ctx, MCS51_ALU_ADD, b_r, false);
                            enc_mov_dir_a(ctx, I8051_SFR_DPL);
                            enc_mov_a_reg(ctx, a, true);
                            enc_alu_a_reg(ctx, MCS51_ALU_ADDC, b_r, true);
                            enc_mov_dir_a(ctx, I8051_SFR_DPH);
                        } else {
                            enc_mov_a_reg(ctx, a, false);
                            enc_alu_a_reg(ctx, MCS51_ALU_ADD, b_r, false);
                            enc_mov_reg_a(ctx, rT, false);
                            enc_mov_dir_a(ctx, I8051_SFR_DPL);
                            enc_mov_a_reg(ctx, a, true);
                            enc_alu_a_reg(ctx, MCS51_ALU_ADDC, b_r, true);
                            enc_mov_reg_a(ctx, rT, true);
                            enc_mov_dir_a(ctx, I8051_SFR_DPH);
                            state_kill_reg(ctx, rT);
                        }
                        if (ld->width == 1u) {
                            enc_movx_a_dptr(ctx);
                            enc_mov_reg_a(ctx, ldst, false);
                            enc_mov_reg_imm(ctx, ldst, true, 0u);
                            if (ldst != rT) {
                                ctx->dptr_kind = DPTR_REG_DISP;
                                ctx->dptr_base = rT;
                                ctx->dptr_disp = 0;
                            } else {
                                ctx->dptr_kind = DPTR_UNKNOWN;
                            }
                        } else {
                            enc_movx_a_dptr(ctx);
                            enc_mov_reg_a(ctx, ldst, false);
                            enc_inc_dptr(ctx);
                            enc_movx_a_dptr(ctx);
                            enc_mov_reg_a(ctx, ldst, true);
                            if (ldst != rT) {
                                ctx->dptr_kind = DPTR_REG_DISP;
                                ctx->dptr_base = rT;
                                ctx->dptr_disp = 1;
                            } else {
                                ctx->dptr_kind = DPTR_UNKNOWN;
                            }
                        }
                        state_kill_reg(ctx, ldst);
                        j = nj;
                        continue;
                    }
                }
            }

            (void)encode_inst(ctx, mf, ins);
        }
    }
    return !ctx->encode_err;
}

static bool i8051_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    I8051EncCtx *ctx      = (I8051EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb           = mf->blocks.len;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
        if (ctx->obj->secs[ctx->cur_sec].len == 0u) {
            ctx->obj->secs[ctx->cur_sec].align = 1u;
        }
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_est_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!blk_est_off) abort();
    uint32_t est_cur = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_est_off[b] = est_cur;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            est_cur += i8051_est_inst_bytes(mf, &blk->insts.data[j]);
        }
    }
    blk_est_off[nb]  = est_cur;
    ctx->blk_est_off = blk_est_off;

    /* Align functions to 1 byte (MCS-51 byte-aligned variable-length ISA). */
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 1u);
    uint64_t fn_start         = cur_pos(ctx);
    ctx->fn_start             = fn_start;
    uint32_t fn_sym           = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                   fn_start, 0u, i8051_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!actual_blk_off) abort();

    bool ok = false;
    for (uint32_t rlvl = 0u; rlvl < 2u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len       = 0u;
        ctx->encode_err    = false;
        ctx->force_long_br = (rlvl > 0u);
        memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));

        if (!i8051_emit_blocks_pass(ctx, mf, blk_skip, actual_blk_off)) {
            ok = false;
            break;
        }

        bool rel8_overflow = false;
        bool need_anchor   = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const I8051Fixup *fx = &ctx->fixups[fi];
            if (fx->kind == I8051_FIX_REL8_BLK) {
                uint64_t dst = actual_blk_off[fx->target_b];
                int64_t rel  = (int64_t)dst - (int64_t)(fx->pos + 1u);
                if (rel < -128 || rel > 127) {
                    rel8_overflow = true;
                    break;
                }
                patch_u8(ctx, fx->pos, (uint8_t)(int8_t)rel);
            } else {
                need_anchor = true;
            }
        }
        if (rel8_overflow) {
            continue; /* Retry with force_long_br = true */
        }

        if (need_anchor) {
            char aname[64];
            snprintf(aname, sizeof(aname), ".Lfn%u", ctx->cur_fn_idx);
            uint32_t anchor = pir_obj_define_sym(ctx->obj, aname, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
                const I8051Fixup *fx = &ctx->fixups[fi];
                if (fx->kind == I8051_FIX_ABS16_BE_BLK) {
                    int64_t add = (int64_t)(actual_blk_off[fx->target_b] - fn_start);
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                          anchor, R_8051_16_BE, add);
                } else if (fx->kind == I8051_FIX_ABS16_BE_OFF) {
                    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos,
                                          anchor, R_8051_16_BE, fx->addend);
                }
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_redir   = NULL;
    ctx->blk_est_off = NULL;
    free(actual_blk_off);
    free(blk_est_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool i8051_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                   const PirTargetSpec *target) {
    I8051EncCtx *ctx = (I8051EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool i8051_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    I8051EncCtx *ctx = (I8051EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_i8051_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_i8051_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    I8051EncCtx *ctx = (I8051EncCtx *)calloc(1u, sizeof(I8051EncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = i8051_obj_emit_header;
    em->emit_function      = i8051_obj_emit_function;
    em->emit_globals       = i8051_obj_emit_globals;
    em->emit_module_footer = i8051_obj_emit_footer;
}
