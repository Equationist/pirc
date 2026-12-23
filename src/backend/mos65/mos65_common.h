/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers & dual-mode ASM/ELF32 emitter shell for
 * MOS 6502, WDC 65C02, and WDC 65816 emitters.
 */

#ifndef PIR_BACKEND_MOS65_COMMON_H
#define PIR_BACKEND_MOS65_COMMON_H

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/mir.h"
#include "obj/obj.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* ELF32 SHT_RELA relocation types for EM_MOS (6502) */
#define R_MOS_NONE      0u
#define R_MOS_IMM8      1u
#define R_MOS_ADDR16    2u
#define R_MOS_ADDR16_LO 3u
#define R_MOS_ADDR16_HI 4u
#define R_MOS_ABS32     5u
#define R_MOS_PCREL_8   6u
#define R_MOS_PCREL_16  7u

/* 6502 / 65C02 / 65816 branch & ALU opcodes */
#define OP_BPL 0x10u
#define OP_BMI 0x30u
#define OP_BVC 0x50u
#define OP_BVS 0x70u
#define OP_BRA 0x80u /* 65C02 / 65816 */
#define OP_BRL 0x82u /* 65816 only */
#define OP_BCC 0x90u
#define OP_BCS 0xB0u
#define OP_BNE 0xD0u
#define OP_BEQ 0xF0u

#define ALU_ORA 0x00u
#define ALU_AND 0x20u
#define ALU_EOR 0x40u
#define ALU_ADC 0x60u
#define ALU_CMP 0xC0u
#define ALU_SBC 0xE0u

/* Zero Page byte address for 16-bit virtual register pair r (0..15 -> $00..$1F). */
static inline uint8_t mos65_zp_lo(MPReg r) {
    return (uint8_t)(((uint32_t)r & 15u) * 2u);
}

/* Declarative upper-bound byte estimate per MIR instruction for 6502 / 65C02. */
static inline uint32_t mos6502_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    static const uint8_t SZ[MI_AVR_TRAP - MI_AVR_LI + 1u] = {
        [MI_AVR_LI         - MI_AVR_LI] =  8u, [MI_AVR_MOV        - MI_AVR_LI] =  8u,
        [MI_AVR_SYM_ADDR   - MI_AVR_LI] =  8u, [MI_AVR_LD         - MI_AVR_LI] = 28u,
        [MI_AVR_ST         - MI_AVR_LI] = 28u, [MI_AVR_PUSH       - MI_AVR_LI] = 26u,
        [MI_AVR_POP        - MI_AVR_LI] = 26u, [MI_AVR_IN_SP      - MI_AVR_LI] =  8u,
        [MI_AVR_OUT_SP     - MI_AVR_LI] =  8u, [MI_AVR_ADJ_SP     - MI_AVR_LI] = 14u,
        [MI_AVR_ADD        - MI_AVR_LI] = 16u, [MI_AVR_ADDI       - MI_AVR_LI] = 16u,
        [MI_AVR_SUB        - MI_AVR_LI] = 16u, [MI_AVR_AND        - MI_AVR_LI] = 14u,
        [MI_AVR_ANDI       - MI_AVR_LI] = 14u, [MI_AVR_OR         - MI_AVR_LI] = 14u,
        [MI_AVR_ORI        - MI_AVR_LI] = 14u, [MI_AVR_XOR        - MI_AVR_LI] = 14u,
        [MI_AVR_XORI       - MI_AVR_LI] = 14u, [MI_AVR_SHL        - MI_AVR_LI] = 44u,
        [MI_AVR_SHLI       - MI_AVR_LI] = 36u, [MI_AVR_SHR        - MI_AVR_LI] = 44u,
        [MI_AVR_SHRI       - MI_AVR_LI] = 36u, [MI_AVR_SAR        - MI_AVR_LI] = 44u,
        [MI_AVR_SARI       - MI_AVR_LI] = 36u, [MI_AVR_SEXT8      - MI_AVR_LI] = 12u,
        [MI_AVR_ZEXT8      - MI_AVR_LI] =  8u, [MI_AVR_CMP_SET    - MI_AVR_LI] = 36u,
        [MI_AVR_SELECT     - MI_AVR_LI] = 24u, [MI_AVR_ATOMIC_LD  - MI_AVR_LI] = 18u,
        [MI_AVR_ATOMIC_ST  - MI_AVR_LI] = 18u, [MI_AVR_ATOMIC_RMW - MI_AVR_LI] = 80u,
        [MI_AVR_ATOMIC_CAS - MI_AVR_LI] = 76u, [MI_AVR_JMP        - MI_AVR_LI] =  3u,
        [MI_AVR_BR_NZ      - MI_AVR_LI] = 10u, [MI_AVR_BR_Z       - MI_AVR_LI] = 10u,
        [MI_AVR_BR_CMP     - MI_AVR_LI] = 28u, [MI_AVR_CALL       - MI_AVR_LI] =  3u,
        [MI_AVR_ICALL      - MI_AVR_LI] = 11u, [MI_AVR_RET        - MI_AVR_LI] =  1u,
        [MI_AVR_TRAP       - MI_AVR_LI] =  1u,
    };
    if (ins->op == MI_NOP)  return 0u;
    if (ins->op == MI_COPY) return 8u;
    if (ins->op == MI_AVR_SWITCH_TBL) {
        uint32_t jtid = ins->ops[1].u.jtable_id;
        uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
        return 36u + nent * 2u;
    }
    if (ins->op >= MI_AVR_LI && ins->op <= MI_AVR_TRAP) {
        uint8_t s = SZ[ins->op - MI_AVR_LI];
        if (s != 0u) return s;
    }
    return 32u;
}

/* Declarative upper-bound byte estimate per MIR instruction for 65816 native 16-bit mode. */
static inline uint32_t mos65816_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    static const uint8_t SZ[MI_AVR_TRAP - MI_AVR_LI + 1u] = {
        [MI_AVR_LI         - MI_AVR_LI] =  5u, [MI_AVR_MOV        - MI_AVR_LI] =  4u,
        [MI_AVR_SYM_ADDR   - MI_AVR_LI] =  5u, [MI_AVR_LD         - MI_AVR_LI] = 18u,
        [MI_AVR_ST         - MI_AVR_LI] = 18u, [MI_AVR_PUSH       - MI_AVR_LI] = 14u,
        [MI_AVR_POP        - MI_AVR_LI] = 14u, [MI_AVR_IN_SP      - MI_AVR_LI] =  4u,
        [MI_AVR_OUT_SP     - MI_AVR_LI] =  4u, [MI_AVR_ADJ_SP     - MI_AVR_LI] =  8u,
        [MI_AVR_ADD        - MI_AVR_LI] = 10u, [MI_AVR_ADDI       - MI_AVR_LI] = 10u,
        [MI_AVR_SUB        - MI_AVR_LI] = 10u, [MI_AVR_AND        - MI_AVR_LI] = 10u,
        [MI_AVR_ANDI       - MI_AVR_LI] = 10u, [MI_AVR_OR         - MI_AVR_LI] = 10u,
        [MI_AVR_ORI        - MI_AVR_LI] = 10u, [MI_AVR_XOR        - MI_AVR_LI] = 10u,
        [MI_AVR_XORI       - MI_AVR_LI] = 10u, [MI_AVR_SHL        - MI_AVR_LI] = 34u,
        [MI_AVR_SHLI       - MI_AVR_LI] = 28u, [MI_AVR_SHR        - MI_AVR_LI] = 34u,
        [MI_AVR_SHRI       - MI_AVR_LI] = 28u, [MI_AVR_SAR        - MI_AVR_LI] = 34u,
        [MI_AVR_SARI       - MI_AVR_LI] = 28u, [MI_AVR_SEXT8      - MI_AVR_LI] = 16u,
        [MI_AVR_ZEXT8      - MI_AVR_LI] =  7u, [MI_AVR_CMP_SET    - MI_AVR_LI] = 32u,
        [MI_AVR_SELECT     - MI_AVR_LI] = 20u, [MI_AVR_ATOMIC_LD  - MI_AVR_LI] = 16u,
        [MI_AVR_ATOMIC_ST  - MI_AVR_LI] = 16u, [MI_AVR_ATOMIC_RMW - MI_AVR_LI] = 64u,
        [MI_AVR_ATOMIC_CAS - MI_AVR_LI] = 60u, [MI_AVR_JMP        - MI_AVR_LI] =  3u,
        [MI_AVR_BR_NZ      - MI_AVR_LI] = 14u, [MI_AVR_BR_Z       - MI_AVR_LI] = 14u,
        [MI_AVR_BR_CMP     - MI_AVR_LI] = 24u, [MI_AVR_CALL       - MI_AVR_LI] =  3u,
        [MI_AVR_ICALL      - MI_AVR_LI] = 10u, [MI_AVR_RET        - MI_AVR_LI] =  1u,
        [MI_AVR_TRAP       - MI_AVR_LI] =  1u,
    };
    if (ins->op == MI_NOP)  return 0u;
    if (ins->op == MI_COPY) return 4u;
    if (ins->op == MI_AVR_SWITCH_TBL) {
        uint32_t jtid = ins->ops[1].u.jtable_id;
        uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
        return 28u + nent * 2u;
    }
    if (ins->op >= MI_AVR_LI && ins->op <= MI_AVR_TRAP) {
        uint8_t s = SZ[ins->op - MI_AVR_LI];
        if (s != 0u) return s;
    }
    return 28u;
}

/* =========================================================================
 * Shared MOS 6502 / 65C02 / 65816 Dual-Mode Emitter Base & Fixup Driver
 * ========================================================================= */

typedef enum {
    M65_FIX_REL8_LOCAL = 0,
    M65_FIX_REL8_BLK,
    M65_FIX_REL16_BLK,
    M65_FIX_ABS16_BLK,
    M65_FIX_ABS16_OFF
} M65FixKind;

typedef struct {
    M65FixKind kind;
    uint64_t   pos;
    uint32_t   target;
    int64_t    addend;
} M65Fixup;

typedef struct Mos65EmitBase Mos65EmitBase;

struct Mos65EmitBase {
    PirAsmBaseCtx        base; /* MUST be first: pir_backend_emit_asm casts em.ctx to PirAsmBaseCtx* */
    FILE                *out; /* non-NULL => text asm mode */
    PirObj              *obj; /* non-NULL => binary ELF32 mode */
    const PirTargetSpec *target;
    bool                 is_c02;

    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    uint64_t        fn_start;
    const uint32_t *blk_redir;
    const uint32_t *blk_est_off;
    uint32_t        cur_blk;
    bool            force_long_br;
    bool            encode_err;

    uint32_t        local_seq;
    uint64_t       *local_off;
    uint32_t        local_cap;

    M65Fixup       *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;

    /* Intra-block Y index register cache */
    bool            y_valid;
    uint16_t        y_val;

    /* Variant hooks */
    const char     *header_comment;
    uint32_t      (*est_bytes)(const MFunc *, const MInst *);
    void          (*emit_mir_inst)(Mos65EmitBase *, const MFunc *, const MInst *, bool, uint32_t);
};

static inline void mos65_y_reset(Mos65EmitBase *c) {
    c->y_valid = false;
}

static inline uint32_t mos65_redir_blk(const Mos65EmitBase *c, uint32_t b) {
    return c->blk_redir ? c->blk_redir[b] : b;
}

static inline uint64_t mos65_cur_pos(const Mos65EmitBase *c) {
    return c->obj ? c->obj->secs[c->cur_sec].len : 0u;
}

static inline void mos65_emit_b(Mos65EmitBase *c, uint8_t b) {
    if (c->obj) pir_obj_emit_u8(c->obj, c->cur_sec, b);
}

static inline void mos65_emit_u16_le(Mos65EmitBase *c, uint16_t v) {
    if (c->obj) {
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)(v & 0xFFu));
        pir_obj_emit_u8(c->obj, c->cur_sec, (uint8_t)((v >> 8u) & 0xFFu));
    }
}

static inline uint32_t mos65_new_local(Mos65EmitBase *c) {
    uint32_t id = c->local_seq++;
    if (c->obj) {
        if (id >= c->local_cap) {
            uint32_t nc = c->local_cap ? c->local_cap * 2u : 64u;
            while (nc <= id) nc *= 2u;
            uint64_t *nl = (uint64_t *)realloc(c->local_off, (size_t)nc * sizeof(uint64_t));
            if (!nl) abort();
            for (uint32_t i = c->local_cap; i < nc; ++i) nl[i] = UINT64_MAX;
            c->local_off = nl;
            c->local_cap = nc;
        }
        c->local_off[id] = UINT64_MAX;
    }
    return id;
}

static inline void mos65_add_fixup(Mos65EmitBase *c, M65FixKind kind, uint64_t pos,
                                   uint32_t target, int64_t addend) {
    if (!c->obj) return;
    if (c->fix_len == c->fix_cap) {
        uint32_t nc = c->fix_cap ? c->fix_cap * 2u : 64u;
        M65Fixup *nf = (M65Fixup *)realloc(c->fixups, (size_t)nc * sizeof(M65Fixup));
        if (!nf) abort();
        c->fixups  = nf;
        c->fix_cap = nc;
    }
    c->fixups[c->fix_len].kind   = kind;
    c->fixups[c->fix_len].pos    = pos;
    c->fixups[c->fix_len].target = target;
    c->fixups[c->fix_len].addend = addend;
    c->fix_len++;
}

static inline void mos65_emit_local_lbl(Mos65EmitBase *c, uint32_t id) {
    mos65_y_reset(c);
    if (c->out) {
        fprintf(c->out, ".Lm%u:\n", id);
    } else {
        c->local_off[id] = mos65_cur_pos(c);
    }
}

static inline const char *mos65_br_mnem(uint8_t op) {
    switch (op) {
        case OP_BPL: return "BPL";
        case OP_BMI: return "BMI";
        case OP_BVC: return "BVC";
        case OP_BVS: return "BVS";
        case OP_BRA: return "BRA";
        case OP_BCC: return "BCC";
        case OP_BCS: return "BCS";
        case OP_BNE: return "BNE";
        case OP_BEQ: return "BEQ";
        default:     return "BNE";
    }
}

static inline uint8_t mos65_invert_br_op(uint8_t op) {
    return (uint8_t)(op ^ 0x20u);
}

static inline bool mos65_blk_short_safe(const Mos65EmitBase *c, uint32_t tb) {
    if (c->force_long_br || !c->blk_est_off) return false;
    int64_t from = (int64_t)c->blk_est_off[c->cur_blk + 1u];
    int64_t to   = (int64_t)c->blk_est_off[tb];
    int64_t d    = to - from;
    return d >= -100 && d <= 100;
}

static inline bool mos65_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                     const PirTargetSpec *target) {
    (void)mod; (void)target;
    Mos65EmitBase *c = (Mos65EmitBase *)em->ctx;
    if (c->out) {
        fprintf(c->out, "\t; Generated by pirc (%s)\n\t.text\n", c->header_comment);
    } else {
        uint32_t tsec = pir_obj_get_section(c->obj, PIR_SEC_TEXT, NULL);
        c->obj->secs[tsec].align = 1u;
    }
    return true;
}

static inline bool mos65_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Mos65EmitBase *c = (Mos65EmitBase *)em->ctx;
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return true;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    uint32_t *est_off   = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    uint64_t *blk_off   = c->obj ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    if (!est_off || (c->obj && !blk_off)) abort();

    uint32_t acc = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        est_off[b] = acc;
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            acc += c->est_bytes(mf, &blk->insts.data[j]);
        }
    }
    est_off[nb] = acc;

    c->cur_fn_idx    = mf->fn_index;
    c->blk_redir     = blk_redir;
    c->blk_est_off   = est_off;
    c->force_long_br = false;

    if (c->out) {
        const PirFunction *fn = mf->pir_fn;
        if (fn->section && fn->section[0]) {
            fprintf(c->out, "\t.section %s,\"ax\",@progbits\n", fn->section);
        } else {
            fputs("\t.text\n", c->out);
        }
        if (fn->linkage == PIR_LINK_EXPORT) {
            fputs("\t.globl ", c->out);
            pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
            fputc('\n', c->out);
        } else if (fn->linkage == PIR_LINK_WEAK) {
            fputs("\t.weak ", c->out);
            pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
            fputc('\n', c->out);
        }
        fputs("\t.type ", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs(", @function\n", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs(":\n", c->out);
        for (uint32_t b = 0u; b < nb; ++b) {
            if (blk_skip[b]) continue;
            c->cur_blk = b;
            mos65_y_reset(c);
            if (b > 0u) fprintf(c->out, ".LF%u_B%u:\n", mf->fn_index, b);
            uint32_t next_b = b + 1u;
            while (next_b < nb && blk_skip[next_b]) next_b++;
            const MBlock *blk = &mf->blocks.data[b];
            PirAsmTailPlan tp = pir_asm_plan_block_tail(blk, blk_redir, next_b, nb);
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (tp.skip_last_jmp && j == tp.last_idx) continue;
                bool inv = (tp.invert_br && j == tp.prev_idx);
                c->emit_mir_inst(c, mf, &blk->insts.data[j], inv, tp.inv_tgt_blk);
            }
        }
        fputs("\t.size ", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs(", .-", c->out);
        pir_asm_emit_sym(c->out, c->target, fn->name, NULL, NULL);
        fputs("\n\n", c->out);
    } else {
        const PirFunction *fn = mf->pir_fn;
        uint32_t sec = pir_obj_begin_func_section(c->obj, fn, false, 1u);
        c->cur_sec = sec;
        uint64_t fn_start = c->obj->secs[sec].len;
        c->fn_start = fn_start;

        uint32_t fn_sym = pir_obj_define_sym(c->obj, fn->name, false, sec, fn_start, 0u,
                                             pir_obj_bind_from_linkage(fn->linkage), PIR_SYM_FUNC);
        char lfn_name[40];
        snprintf(lfn_name, sizeof(lfn_name), ".Lfn%u", mf->fn_index);
        uint32_t lfn_sym = pir_obj_define_sym(c->obj, lfn_name, true, sec, fn_start, 0u,
                                              PIR_SYM_LOCAL, PIR_SYM_NOTYPE);

        for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
            c->obj->secs[sec].len = fn_start;
            c->fix_len    = 0u;
            c->local_seq  = 0u;
            c->encode_err = false;
            uint32_t rel_base = c->obj->secs[sec].reloc_len;

            for (uint32_t b = 0u; b < nb; ++b) {
                if (blk_skip[b]) continue;
                blk_off[b] = mos65_cur_pos(c);
                c->cur_blk = b;
                mos65_y_reset(c);
                uint32_t next_b = b + 1u;
                while (next_b < nb && blk_skip[next_b]) next_b++;
                const MBlock *blk = &mf->blocks.data[b];
                PirAsmTailPlan tp = pir_asm_plan_block_tail(blk, blk_redir, next_b, nb);
                for (uint32_t j = 0u; j < blk->insts.len && !c->encode_err; ++j) {
                    if (tp.skip_last_jmp && j == tp.last_idx) continue;
                    bool inv = (tp.invert_br && j == tp.prev_idx);
                    c->emit_mir_inst(c, mf, &blk->insts.data[j], inv, tp.inv_tgt_blk);
                }
            }
            if (c->encode_err) break;

            bool overflow = false;
            for (uint32_t i = 0u; i < c->fix_len; ++i) {
                const M65Fixup *fx = &c->fixups[i];
                if (fx->kind == M65_FIX_REL8_LOCAL) {
                    int64_t d = (int64_t)c->local_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == M65_FIX_REL8_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 1u);
                    if (d < -128 || d > 127) { overflow = true; break; }
                    c->obj->secs[sec].data[fx->pos] = (uint8_t)(int8_t)d;
                } else if (fx->kind == M65_FIX_REL16_BLK) {
                    int64_t d = (int64_t)blk_off[fx->target] - (int64_t)(fx->pos + 2u);
                    if (d < -32768 || d > 32767) { c->encode_err = true; break; }
                    uint16_t u = (uint16_t)(int16_t)d;
                    c->obj->secs[sec].data[fx->pos]      = (uint8_t)(u & 0xFFu);
                    c->obj->secs[sec].data[fx->pos + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
                } else if (fx->kind == M65_FIX_ABS16_BLK) {
                    int64_t off_in_fn = (int64_t)(blk_off[fx->target] - fn_start);
                    pir_obj_add_elf_reloc(c->obj, sec, fx->pos, lfn_sym, R_MOS_ADDR16, off_in_fn);
                } else if (fx->kind == M65_FIX_ABS16_OFF) {
                    pir_obj_add_elf_reloc(c->obj, sec, fx->pos, lfn_sym, R_MOS_ADDR16, fx->addend);
                }
            }
            if (!overflow) break;
            c->obj->secs[sec].reloc_len = rel_base;
            c->force_long_br = true;
        }
        pir_obj_set_sym_size(c->obj, fn_sym, c->obj->secs[sec].len - fn_start);
    }

    free(blk_redir);
    free(blk_skip);
    free(est_off);
    free(blk_off);
    return !c->encode_err;
}

static inline bool mos65_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                      const PirTargetSpec *target) {
    Mos65EmitBase *c = (Mos65EmitBase *)em->ctx;
    if (c->out) return pir_asm_emit_globals(c->out, mod, target, NULL);
    return pir_obj_emit_globals(c->obj, mod, target);
}

static inline bool mos65_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                     const PirTargetSpec *target) {
    (void)mod; (void)target;
    Mos65EmitBase *c = (Mos65EmitBase *)em->ctx;
    free(c->local_off);
    free(c->fixups);
    c->local_off = NULL;
    c->fixups    = NULL;
    return true;
}

static inline void mos65_emitter_init_common(
    PirCodeEmitter *em, FILE *out, PirObj *obj, const PirTargetSpec *target,
    const char *header_comment,
    uint32_t (*est_bytes)(const MFunc *, const MInst *),
    void (*emit_mir_inst)(Mos65EmitBase *, const MFunc *, const MInst *, bool, uint32_t)) {
    Mos65EmitBase *c = (Mos65EmitBase *)calloc(1u, sizeof(Mos65EmitBase));
    if (!c) abort();
    c->out            = out;
    c->obj            = obj;
    c->target         = target;
    c->is_c02         = (target && target->arch == PIR_ARCH_MOS65C02);
    c->header_comment = header_comment;
    c->est_bytes      = est_bytes;
    c->emit_mir_inst  = emit_mir_inst;
    em->ctx                = c;
    em->emit_module_header = mos65_emit_header;
    em->emit_function      = mos65_emit_function;
    em->emit_globals       = mos65_emit_globals;
    em->emit_module_footer = mos65_emit_footer;
}

#endif /* PIR_BACKEND_MOS65_COMMON_H */
