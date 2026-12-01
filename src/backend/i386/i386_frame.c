/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * x86 32-bit (i386 / SysV cdecl) Frame Lowering.
 *
 * Stack alignment invariant:
 *   - Caller's `esp` is 16-byte aligned immediately before `call`.
 *   - `call` pushes 4B return address -> `esp ≡ 12 (mod 16)` on entry.
 *   - `push ebp; mov ebp, esp` -> `ebp ≡ 8 (mod 16)`, `[ebp + 8]` = arg 0.
 *   - `sub esp, local_frame_size` where `local_frame_size ≡ 8 (mod 16)` keeps
 *     `esp ≡ 0 (mod 16)` at every call site!
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* Round `cur` up so that `(ebp - cur)` is aligned to `al` (given `ebp ≡ 8 (mod 16)`). */
static uint64_t align_down_from_ebp(uint64_t cur, uint64_t al) {
    if (al <= 1u) return cur;
    if (al <= 8u) return pir_frame_align_up_u64(cur, al);
    /* For al >= 16 (e.g. 16): require (8 - cur) ≡ 0 (mod 16) <=> cur ≡ 8 (mod 16). */
    return pir_frame_align_up_u64(cur + 8u, 16u) - 8u;
}

static void emit_i386_lea(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_X64_LEA, 4u, loc, mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
}

static void emit_i386_mem(MInstVec *out, bool is_load, MPReg reg, MPReg base, int64_t off,
                          uint8_t width, bool is_signed, uint32_t loc) {
    bool is_fp = x64_is_fp_preg(reg);
    MOpcode mop = is_fp ? (is_load ? MI_X64_MOVX_RM : MI_X64_MOVX_MR)
                        : (is_load ? MI_X64_MOV_RM  : MI_X64_MOV_MR);
    MInst m = minst_make_3(mop, width, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(base), mop_imm(off));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static void emit_i386_sp_adj(MInstVec *out, bool is_sub, uint64_t bytes, uint32_t loc) {
    if (bytes == 0u) return;
    PIR_VEC_PUSH(out, minst_make_2(is_sub ? MI_X64_SUB_RI : MI_X64_ADD_RI, 4u, loc,
        mop_preg_defuse(X64_RSP), mop_imm((int64_t)bytes)));
}

bool pir_i386_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan all instructions for any use/def of callee-saved GP regs (ebx, esi, edi),
     *    including pcopy scratch and pseudo-ops that need esi/edi during expansion. */
    uint32_t cs_mask = mf->used_callee_gp_mask;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_VA_START || ins->op == MI_COPY_OUTARG_MEM) {
                cs_mask |= (1u << x64_reg_num(I386_SCRATCH_GP0)) |
                           (1u << x64_reg_num(I386_SCRATCH_GP1));
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG) {
                    MPReg p = ins->ops[k].u.preg;
                    if (p == X64_RBX || p == X64_RSI || p == X64_RDI) {
                        cs_mask |= (1u << x64_reg_num(p));
                    }
                }
            }
        }
    }
    mf->used_callee_gp_mask = cs_mask;

    static const MPReg CS_CAND[3] = { X64_RBX, X64_RSI, X64_RDI };
    MPReg cs_gp[3];
    uint32_t n_cs_gp = 0u;
    for (uint32_t i = 0u; i < 3u; ++i) {
        if ((cs_mask & (1u << x64_reg_num(CS_CAND[i]))) != 0u) {
            cs_gp[n_cs_gp++] = CS_CAND[i];
        }
    }

    /* 2. Decide whether to omit ebp (leaf functions with <=4B slot alignment). */
    uint32_t max_slot_al = 1u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        if (mf->slots.data[s].align > max_slot_al) max_slot_al = mf->slots.data[s].align;
    }
    bool omit_fp = (!mf->has_calls && !mf->has_alloca_dyn && !mf->is_variadic && max_slot_al <= 4u);
    MPReg base_reg = omit_fp ? X64_RSP : X64_RBP;

    uint64_t cur = 0u;
    int64_t cs_gp_off[3] = { 0, 0, 0 };
    uint64_t inarg_base = 8u; /* [ebp + 8] above saved ebp + return eip */

    if (omit_fp) {
        /* Lay out slots at positive offsets from esp: [esp + 0 .. local_frame_size - 1].
         * Place small slots (<= 64B) closest to esp for disp8 encoding. */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                uint64_t sz = mf->slots.data[s].size;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint32_t al = mf->slots.data[s].align;
                if (al < 1u) al = 1u;
                cur = pir_frame_align_up_u64(cur, (uint64_t)al);
                mf->slots.data[s].fp_offset = (int64_t)cur;
                cur += sz;
            }
        }
        mf->local_frame_size = pir_frame_align_up_u64(cur, 4u);
        inarg_base = mf->local_frame_size + (uint64_t)n_cs_gp * 4u + 4u;
    } else {
        /* Lay out fixed negative offsets below ebp (ebp ≡ 8 mod 16). */
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cur += 4u;
            cs_gp_off[i] = -(int64_t)cur;
        }

        /* Assign small slots (<= 64B) closest to ebp first for compact disp8 encoding. */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                uint64_t sz = mf->slots.data[s].size;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint32_t al = mf->slots.data[s].align;
                if (al < 1u) al = 1u;
                cur += sz;
                cur = align_down_from_ebp(cur, (uint64_t)al);
                mf->slots.data[s].fp_offset = -(int64_t)cur;
            }
        }

        if (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u) {
            cur = align_down_from_ebp(cur, 16u);
            cur += pir_frame_align_up_u64(mf->max_out_args_bytes, 16u);
        }

        /* Keep esp 16-byte aligned when calls/dyn-alloca exist (local_frame_size ≡ 8 mod 16). */
        if (cur > 0u || mf->has_calls || mf->has_alloca_dyn) {
            mf->local_frame_size = align_down_from_ebp(cur, 16u);
        } else {
            mf->local_frame_size = 0u;
        }
    }

    /* 3. Rewrite every block: prepend prologue in block 0, expand pseudos, emit epilogue before RET. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            uint32_t ploc = (blk->insts.len > 0u) ? blk->insts.data[0].loc_idx : 0u;

            if (omit_fp) {
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 4u, ploc, mop_preg_use(cs_gp[i])));
                }
                emit_i386_sp_adj(&out, true, mf->local_frame_size, ploc);
            } else {
                PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 4u, ploc, mop_preg_use(X64_RBP)));

                MInst set_fp = minst_make_1(MI_X64_MOV_RSP, 4u, ploc, mop_preg_def(X64_RBP));
                set_fp.aux_id   = 0u;
                PIR_VEC_PUSH(&out, set_fp);

                emit_i386_sp_adj(&out, true, mf->local_frame_size, ploc);

                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    emit_i386_mem(&out, false, cs_gp[i], X64_RBP, cs_gp_off[i], 4u, false, ploc);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) continue;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                MInst mv = minst_make(x64_is_fp_preg(d) ? MI_X64_MOVX_RR : MI_X64_MOV_RR,
                                      ins.width, loc);
                mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                PIR_VEC_PUSH(&out, mv);
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                emit_i386_lea(&out, dst, base_reg, off, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                emit_i386_mem(&out, true, dst, base_reg, off, ins.width, ins.is_signed, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                if (ins.ops[0].kind == MOP_IMM) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MI, ins.width, loc,
                        mop_imm(ins.ops[0].u.imm), mop_preg_use(base_reg), mop_imm(off)));
                } else {
                    emit_i386_mem(&out, false, ins.ops[0].u.preg, base_reg, off, ins.width, false, loc);
                }
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (int64_t)inarg_base + ins.ops[1].u.imm;
                emit_i386_mem(&out, true, dst, base_reg, off, ins.width, ins.is_signed, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (int64_t)inarg_base + ins.ops[1].u.imm;
                emit_i386_lea(&out, dst, base_reg, off, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_i386_mem(&out, false, src, X64_RSP, off, ins.width, false, loc);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_ptr = ins.ops[0].u.preg;
                int64_t dst_off = ins.ops[1].u.imm;
                uint64_t rem = (uint64_t)ins.aux_id;
                MPReg tmp = (src_ptr == I386_SCRATCH_GP0) ? I386_SCRATCH_GP1 : I386_SCRATCH_GP0;
                int64_t cur_off = 0;
                static const uint8_t CHUNKS[3] = { 4u, 2u, 1u };
                for (uint32_t ci = 0u; ci < 3u && rem > 0u; ++ci) {
                    uint8_t cw = CHUNKS[ci];
                    while (rem >= cw) {
                        emit_i386_mem(&out, true, tmp, src_ptr, cur_off, cw, false, loc);
                        emit_i386_mem(&out, false, tmp, X64_RSP, dst_off + cur_off, cw, false, loc);
                        cur_off += cw;
                        rem     -= cw;
                    }
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 16u);
                    emit_i386_sp_adj(&out, true, bytes, loc);
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 16u);
                    emit_i386_sp_adj(&out, false, bytes, loc);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == I386_SCRATCH_GP0) ? I386_SCRATCH_GP1 : I386_SCRATCH_GP0;
                int64_t va_off = 8 + (int64_t)mf->va_fixed_stack_bytes;
                emit_i386_lea(&out, tmp, X64_RBP, va_off, loc);
                emit_i386_mem(&out, false, tmp, ap_ptr, 0, 4u, false, loc);
                continue;
            }
            if (ins.op == MI_X64_RET) {
                if (omit_fp) {
                    emit_i386_sp_adj(&out, false, mf->local_frame_size, loc);
                    for (uint32_t i = n_cs_gp; i-- > 0u; ) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 4u, loc, mop_preg_def(cs_gp[i])));
                    }
                } else {
                    for (uint32_t i = n_cs_gp; i-- > 0u; ) {
                        emit_i386_mem(&out, true, cs_gp[i], X64_RBP, cs_gp_off[i], 4u, false, loc);
                    }
                    if (mf->local_frame_size > 0u || mf->has_alloca_dyn) {
                        MInst rst_sp = minst_make_1(MI_X64_MOV_RSP, 4u, loc, mop_preg_use(X64_RBP));
                        rst_sp.aux_id   = 1u;
                        PIR_VEC_PUSH(&out, rst_sp);
                    }
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 4u, loc, mop_preg_def(X64_RBP)));
                }

                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    return true;
}
