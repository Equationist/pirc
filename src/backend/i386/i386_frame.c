/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
#include "backend/asm_common.h"
#include "backend/isel_common.h"
#include "backend/x64/x86_common.h"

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

static void emit_i386_epilogue(MInstVec *out, const MFunc *mf, bool omit_fp,
                               const MPReg *cs_gp, uint32_t n_cs_gp, const int64_t *cs_gp_off,
                               uint32_t loc) {
    if (omit_fp) {
        emit_i386_sp_adj(out, false, mf->local_frame_size, loc);
        for (uint32_t i = n_cs_gp; i-- > 0u; ) {
            PIR_VEC_PUSH(out, minst_make_1(MI_X64_POP, 4u, loc, mop_preg_def(cs_gp[i])));
        }
    } else {
        for (uint32_t i = n_cs_gp; i-- > 0u; ) {
            emit_i386_mem(out, true, cs_gp[i], X64_RBP, cs_gp_off[i], 4u, false, loc);
        }
        if (mf->local_frame_size > 0u || mf->has_alloca_dyn) {
            MInst rst_sp = minst_make_1(MI_X64_MOV_RSP, 4u, loc, mop_preg_use(X64_RBP));
            rst_sp.aux_id   = 1u;
            PIR_VEC_PUSH(out, rst_sp);
        }
        PIR_VEC_PUSH(out, minst_make_1(MI_X64_POP, 4u, loc, mop_preg_def(X64_RBP)));
    }
}

static bool i386_kills_scratch(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_JMP: case MI_X64_RET: case MI_X64_SWITCH_TBL: case MI_X64_UD2:
        case MI_X64_CALL: case MI_X64_CALL_IND:
            return true;
        default:
            return ins->is_call;
    }
}

static bool i386_is_barrier(const MInst *ins) {
    if (i386_kills_scratch(ins)) return true;
    switch ((unsigned)ins->op) {
        case MI_X64_JCC:
        case MI_X64_MFENCE: case MI_X64_ATOMIC_RMW: case MI_X64_ATOMIC_CAS:
        case MI_X64_MOV_RSP: case MI_X64_PUSH: case MI_X64_POP:
        case MI_VA_START: case MI_CALL_ADJ_DOWN: case MI_CALL_ADJ_UP:
            return true;
        default:
            return false;
    }
}

static uint32_t i386_gp_read_mask(const MInst *ins) {
    uint32_t m = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use && !x64_is_fp_preg(ins->ops[k].u.preg)) {
            m |= (1u << (x64_reg_num(ins->ops[k].u.preg) & 7u));
        }
    }
    if (ins->op == MI_X64_MOV_MR && ins->width == 1u && ins->ops[0].kind == MOP_PREG &&
        x64_reg_num(ins->ops[0].u.preg) >= 4u) {
        /* 8-bit store of esi/edi/ebp borrows eax or ecx via xchg. */
        m |= (1u << 0u) | (1u << 1u);
    }
    if (ins->is_call || ins->op == MI_X64_RET) m |= (1u << 4u); /* esp */
    return m;
}

static uint32_t i386_gp_write_mask(const MInst *ins) {
    uint32_t m = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def && !x64_is_fp_preg(ins->ops[k].u.preg)) {
            m |= (1u << (x64_reg_num(ins->ops[k].u.preg) & 7u));
        }
    }
    if (ins->is_call) {
        /* cdecl caller-saved: eax, ecx, edx. */
        m |= (1u << 0u) | (1u << 1u) | (1u << 2u);
    }
    if (ins->op == MI_X64_PUSH || ins->op == MI_X64_POP) m |= (1u << 4u);
    return m;
}

static bool i386_reg_dead_after_in_blk(const MInst *insts, uint32_t len, uint32_t pos,
                                       MPReg r, bool edi_promoted) {
    if (x64_is_fp_preg(r)) return false;
    uint32_t bit = 1u << (x64_reg_num(r) & 7u);
    bool is_scr = (r == I386_SCRATCH_GP0) || (!edi_promoted && r == I386_SCRATCH_GP1);
    for (uint32_t k = pos + 1u; k < len; ++k) {
        if (insts[k].op == MI_NOP) continue;
        if (i386_gp_read_mask(&insts[k]) & bit) return false;
        if (i386_kills_scratch(&insts[k])) return is_scr;
        if (i386_is_barrier(&insts[k])) return false;
        if (i386_gp_write_mask(&insts[k]) & bit) return true;
    }
    return is_scr;
}

static uint32_t i386_resolve_tramp(const MFunc *mf, uint32_t bid) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t step = 0u; step < 8u && bid < nb; ++step) {
        const MBlock *blk = &mf->blocks.data[bid];
        uint32_t live = 0u;
        uint32_t tgt  = UINT32_MAX;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_COPY && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            live++;
            if (ins->op == MI_X64_JMP && ins->ops[0].kind == MOP_BLOCK) tgt = ins->ops[0].u.block_id;
        }
        if (live == 1u && tgt != UINT32_MAX && tgt != bid) bid = tgt;
        else break;
    }
    return bid;
}

static bool i386_idom_dominates(const uint32_t *idom, uint32_t dom_b, uint32_t target_b) {
    if (dom_b == target_b || dom_b == 0u) return true;
    if (target_b == 0u) return false;
    if (idom[target_b] == UINT32_MAX) return true; /* unreachable target */
    uint32_t cur = target_b;
    while (cur != 0u && cur != UINT32_MAX) {
        if (cur == dom_b) return true;
        uint32_t next = idom[cur];
        if (next == cur) break;
        cur = next;
    }
    return cur == dom_b;
}

static void i386_compute_blk_weights(const MFunc *mf, uint32_t *weights) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) weights[b] = 1u;
    if (nb == 0u) return;

    uint32_t *tramp    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *pred_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *succ_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!tramp || !pred_off || !succ_off) abort();
    for (uint32_t b = 0u; b < nb; ++b) tramp[b] = i386_resolve_tramp(mf, b);

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_X64_JMP || ins->op == MI_X64_RET || ins->op == MI_X64_UD2 ||
                ins->op == MI_X64_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    uint32_t t = tramp[ins->ops[k].u.block_id];
                    if (t < nb) {
                        pred_off[t + 1u]++;
                        succ_off[b + 1u]++;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = tramp[b + 1u];
            if (t < nb) {
                pred_off[t + 1u]++;
                succ_off[b + 1u]++;
            }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        pred_off[b + 1u] += pred_off[b];
        succ_off[b + 1u] += succ_off[b];
    }
    uint32_t te = pred_off[nb];
    uint32_t *preds = te ? (uint32_t *)malloc((size_t)te * sizeof(uint32_t)) : NULL;
    uint32_t *succs = te ? (uint32_t *)malloc((size_t)te * sizeof(uint32_t)) : NULL;
    uint32_t *pcur  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *scur  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *in_lp = (uint8_t *)malloc((size_t)nb);
    uint32_t *stk   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if ((te && (!preds || !succs)) || !pcur || !scur || !in_lp || !stk) abort();
    memcpy(pcur, pred_off, (size_t)nb * sizeof(uint32_t));
    memcpy(scur, succ_off, (size_t)nb * sizeof(uint32_t));

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_X64_JMP || ins->op == MI_X64_RET || ins->op == MI_X64_UD2 ||
                ins->op == MI_X64_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    uint32_t t = tramp[ins->ops[k].u.block_id];
                    if (t < nb) {
                        preds[pcur[t]++] = b;
                        succs[scur[b]++] = t;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = tramp[b + 1u];
            if (t < nb) {
                preds[pcur[t]++] = b;
                succs[scur[b]++] = t;
            }
        }
    }

    /* Compute reverse post-order from block 0 via iterative DFS. */
    uint32_t *rpo_order = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *rpo_num   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *idom      = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_edge  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!rpo_order || !rpo_num || !idom || !dfs_edge) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        rpo_num[b] = UINT32_MAX;
        idom[b]    = UINT32_MAX;
    }
    memset(in_lp, 0, (size_t)nb);
    uint32_t nreach = 0u;
    {
        uint32_t sp = 0u;
        in_lp[0]    = 1u;
        stk[sp]     = 0u;
        dfs_edge[sp] = succ_off[0];
        sp++;
        while (sp > 0u) {
            uint32_t b = stk[sp - 1u];
            uint32_t e = dfs_edge[sp - 1u];
            if (e < succ_off[b + 1u]) {
                dfs_edge[sp - 1u] = e + 1u;
                uint32_t t = succs[e];
                if (!in_lp[t]) {
                    in_lp[t]     = 1u;
                    stk[sp]      = t;
                    dfs_edge[sp] = succ_off[t];
                    sp++;
                }
            } else {
                sp--;
                rpo_order[nreach++] = b; /* post-order; reversed below */
            }
        }
        for (uint32_t l = 0u, r = nreach; l + 1u < r; ++l, --r) {
            uint32_t tmp = rpo_order[l];
            rpo_order[l] = rpo_order[r - 1u];
            rpo_order[r - 1u] = tmp;
        }
        for (uint32_t ri = 0u; ri < nreach; ++ri) {
            rpo_num[rpo_order[ri]] = ri;
        }
    }

    /* Cooper-Harvey-Kennedy iterative dominator tree (computed once in ~O(V + E)). */
    idom[0] = 0u;
    bool dom_changed = true;
    while (dom_changed) {
        dom_changed = false;
        for (uint32_t ri = 1u; ri < nreach; ++ri) {
            uint32_t b = rpo_order[ri];
            uint32_t new_idom = UINT32_MAX;
            for (uint32_t e = pred_off[b]; e < pred_off[b + 1u]; ++e) {
                uint32_t p = preds[e];
                if (p == b || idom[p] == UINT32_MAX) continue;
                if (new_idom == UINT32_MAX) {
                    new_idom = p;
                } else {
                    uint32_t f1 = p, f2 = new_idom;
                    while (f1 != f2) {
                        while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                        while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                    }
                    new_idom = f1;
                }
            }
            if (new_idom != UINT32_MAX && idom[b] != new_idom) {
                idom[b] = new_idom;
                dom_changed = true;
            }
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    uint32_t hdr = tramp[ins->ops[k].u.block_id];
                    if (hdr < nb && i386_idom_dominates(idom, hdr, b)) {
                        memset(in_lp, 0, nb);
                        in_lp[hdr] = 1u;
                        uint32_t sp = 0u;
                        if (!in_lp[b]) { in_lp[b] = 1u; stk[sp++] = b; }
                        while (sp > 0u) {
                            uint32_t x = stk[--sp];
                            for (uint32_t e = pred_off[x]; e < pred_off[x + 1u]; ++e) {
                                uint32_t p = preds[e];
                                if (!in_lp[p]) { in_lp[p] = 1u; stk[sp++] = p; }
                            }
                        }
                        for (uint32_t x = 0u; x < nb; ++x) {
                            if (in_lp[x] && weights[x] < (1u << 20)) weights[x] *= 16u;
                        }
                    }
                }
            }
        }
    }

    free(tramp); free(pred_off); free(succ_off); free(preds); free(succs);
    free(pcur); free(scur); free(in_lp); free(stk);
    free(rpo_order); free(rpo_num); free(idom); free(dfs_edge);
}

static bool i386_is_2addr_alu(MOpcode op) {
    switch ((unsigned)op) {
        case MI_X64_ADD_RR: case MI_X64_ADD_RI: case MI_X64_SUB_RR: case MI_X64_SUB_RI:
        case MI_X64_AND_RR: case MI_X64_AND_RI: case MI_X64_OR_RR:  case MI_X64_OR_RI:
        case MI_X64_XOR_RR: case MI_X64_XOR_RI: case MI_X64_IMUL_RR:
        case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI: case MI_X64_ROR_RI:
        case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL: case MI_X64_ROR_CL:
        case MI_X64_NEG:    case MI_X64_NOT:    case MI_X64_BSWAP:
            return true;
        default:
            return false;
    }
}

static bool i386_is_comm_alu_rr(MOpcode op) {
    return op == MI_X64_ADD_RR || op == MI_X64_AND_RR ||
           op == MI_X64_OR_RR  || op == MI_X64_XOR_RR || op == MI_X64_IMUL_RR;
}

static void i386_peephole_block(MBlock *blk, MPReg base_reg, bool has_frame_addr, bool edi_promoted) {
    MInst *insts = blk->insts.data;
    uint32_t len = blk->insts.len;
    if (len == 0u) return;

    /* 0a. Commutative spill-swap folding:
     *     `mov [base+off], r1; mov r1, r2; mov scr, [base+off]; <comm_op> r1, scr`
     *     -> keep `mov [base+off], r1` (swept later if dead), replace rest with `<comm_op> r1, r2`! */
    for (uint32_t j = 0u; j + 3u < len; ++j) {
        MInst *s0 = &insts[j], *m1 = &insts[j + 1u], *l2 = &insts[j + 2u], *a3 = &insts[j + 3u];
        if (s0->op == MI_X64_MOV_MR && s0->width == 4u && !s0->is_volatile &&
            s0->ops[1].kind == MOP_PREG && s0->ops[1].u.preg == base_reg && s0->ops[2].kind == MOP_IMM &&
            m1->op == MI_X64_MOV_RR &&
            l2->op == MI_X64_MOV_RM && l2->width == 4u && !l2->is_volatile &&
            l2->ops[1].kind == MOP_PREG && l2->ops[1].u.preg == base_reg && l2->ops[2].kind == MOP_IMM &&
            l2->ops[2].u.imm == s0->ops[2].u.imm &&
            i386_is_comm_alu_rr(a3->op)) {
            MPReg r1  = s0->ops[0].u.preg;
            MPReg r2  = m1->ops[1].u.preg;
            MPReg scr = l2->ops[0].u.preg;
            if (m1->ops[0].u.preg == r1 && r1 != r2 && scr != r1 && scr != r2 &&
                a3->ops[0].u.preg == r1 && a3->ops[1].u.preg == scr &&
                i386_reg_dead_after_in_blk(insts, len, j + 3u, scr, edi_promoted)) {
                m1->op = MI_NOP; m1->op_count = 0u;
                l2->op = MI_NOP; l2->op_count = 0u;
                a3->ops[1].u.preg = r2;
                j += 3u;
                continue;
            }
        }
    }

    /* 0b. Register-only commutative swap folding:
     *     `mov scr, r1; mov r1, r2; <comm_op> r1, scr` (scr dead after) -> `<comm_op> r1, r2`! */
    for (uint32_t j = 0u; j + 2u < len; ++j) {
        MInst *m0 = &insts[j], *m1 = &insts[j + 1u], *a2 = &insts[j + 2u];
        if (m0->op == MI_X64_MOV_RR && m1->op == MI_X64_MOV_RR && i386_is_comm_alu_rr(a2->op)) {
            MPReg scr = m0->ops[0].u.preg;
            MPReg r1  = m0->ops[1].u.preg;
            MPReg r2  = m1->ops[1].u.preg;
            if (m1->ops[0].u.preg == r1 && scr != r1 && scr != r2 && r1 != r2 &&
                a2->ops[0].u.preg == r1 && a2->ops[1].u.preg == scr &&
                i386_reg_dead_after_in_blk(insts, len, j + 2u, scr, edi_promoted)) {
                m0->op = MI_NOP; m0->op_count = 0u;
                m1->op = MI_NOP; m1->op_count = 0u;
                a2->ops[1].u.preg = r2;
                j += 2u;
                continue;
            }
        }
    }

    /* 0c. Fold promoted-reg read-modify-write triplets:
     *    `mov scr, R; <2-addr-op> scr, ...; mov R, scr` -> `<2-addr-op> R, ...` (e.g. `dec ebp`!). */
    for (uint32_t j = 0u; j + 2u < len; ++j) {
        MInst *m0 = &insts[j], *m1 = &insts[j + 1u], *m2 = &insts[j + 2u];
        if (m0->op == MI_X64_MOV_RR && i386_is_2addr_alu(m1->op) && m2->op == MI_X64_MOV_RR) {
            MPReg scr = m0->ops[0].u.preg;
            MPReg reg = m0->ops[1].u.preg;
            bool cl_shift = (m1->op == MI_X64_SHL_CL || m1->op == MI_X64_SHR_CL ||
                             m1->op == MI_X64_SAR_CL || m1->op == MI_X64_ROR_CL);
            if (cl_shift && scr == X64_RCX) continue;
            if (scr != reg && m1->op_count >= 1u &&
                m1->ops[0].kind == MOP_PREG && m1->ops[0].u.preg == scr &&
                m2->ops[0].u.preg == reg && m2->ops[1].u.preg == scr &&
                i386_reg_dead_after_in_blk(insts, len, j + 2u, scr, edi_promoted)) {
                /* Safe if m1's second operand (if any) is not scr (or if it is, becomes reg too). */
                for (uint8_t k = 0u; k < m1->op_count; ++k) {
                    if (m1->ops[k].kind == MOP_PREG && m1->ops[k].u.preg == scr) {
                        m1->ops[k].u.preg = reg;
                    }
                }
                m0->op = MI_NOP; m0->op_count = 0u;
                m2->op = MI_NOP; m2->op_count = 0u;
                j += 2u;
                continue;
            }
        }
    }

    /* 1. Copy-chain folding for scratch/dead MOV_RR and MOV_RI into following instruction. */
    for (uint32_t j = 0u; j + 1u < len; ++j) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP) continue;
        MInst *nx = &insts[j + 1u];
        if (nx->op == MI_NOP) continue;

        /* mov d, s; mov d, [d + disp] -> mov d, [s + disp]. */
        if (ins->op == MI_X64_MOV_RR && nx->op == MI_X64_MOV_RM &&
            nx->ops[0].u.preg == ins->ops[0].u.preg &&
            nx->ops[1].u.preg == ins->ops[0].u.preg) {
            nx->ops[1].u.preg = ins->ops[1].u.preg;
            ins->op = MI_NOP; ins->op_count = 0u;
            continue;
        }
        /* mov scr, src; mov [base+off], scr -> mov [base+off], src (when scr dead after). */
        if (ins->op == MI_X64_MOV_RR && nx->op == MI_X64_MOV_MR && nx->width == 4u &&
            nx->ops[0].u.preg == ins->ops[0].u.preg &&
            nx->ops[1].u.preg != ins->ops[0].u.preg &&
            i386_reg_dead_after_in_blk(insts, len, j + 1u, ins->ops[0].u.preg, edi_promoted)) {
            nx->ops[0].u.preg = ins->ops[1].u.preg;
            ins->op = MI_NOP; ins->op_count = 0u;
            continue;
        }
        /* mov scr, imm; mov [base+off], scr -> mov [base+off], imm (when scr dead after). */
        if (ins->op == MI_X64_MOV_RI && ins->aux_id == 0u &&
            nx->op == MI_X64_MOV_MR && nx->width == 4u && !nx->is_volatile &&
            nx->ops[0].u.preg == ins->ops[0].u.preg &&
            nx->ops[1].u.preg != ins->ops[0].u.preg &&
            i386_reg_dead_after_in_blk(insts, len, j + 1u, ins->ops[0].u.preg, edi_promoted)) {
            *nx = minst_make_3(MI_X64_MOV_MI, 4u, nx->loc_idx,
                mop_imm(ins->ops[1].u.imm), nx->ops[1], nx->ops[2]);
            ins->op = MI_NOP; ins->op_count = 0u;
            continue;
        }
        /* mov scr, src; mov dst, scr -> mov dst, src (when scr dead after). */
        if (ins->op == MI_X64_MOV_RR && nx->op == MI_X64_MOV_RR &&
            nx->ops[1].u.preg == ins->ops[0].u.preg &&
            i386_reg_dead_after_in_blk(insts, len, j + 1u, ins->ops[0].u.preg, edi_promoted)) {
            nx->ops[1].u.preg = ins->ops[1].u.preg;
            ins->op = MI_NOP; ins->op_count = 0u;
            if (nx->ops[0].u.preg == nx->ops[1].u.preg) { nx->op = MI_NOP; nx->op_count = 0u; }
            continue;
        }
        /* mov scr, [base+off]; mov dst, scr -> mov dst, [base+off] (when scr dead after). */
        if (ins->op == MI_X64_MOV_RM && nx->op == MI_X64_MOV_RR &&
            nx->ops[1].u.preg == ins->ops[0].u.preg &&
            i386_reg_dead_after_in_blk(insts, len, j + 1u, ins->ops[0].u.preg, edi_promoted)) {
            ins->ops[0].u.preg = nx->ops[0].u.preg;
            nx->op = MI_NOP; nx->op_count = 0u;
            continue;
        }
    }

    /* 2. Intra-block STLF spill forwarding + dead spill-store elimination!
     *    Only safe to skip non-base_reg aliasing if !has_frame_addr (no stack pointers escaped). */
    typedef struct { int64_t off; MPReg reg; uint32_t store_idx; bool used_since_store; } I386Stlf;
    I386Stlf stlf[24];
    uint32_t nstlf = 0u;
    uint32_t base_bit = 1u << (x64_reg_num(base_reg) & 7u);

    for (uint32_t j = 0u; j < len; ++j) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP) continue;
        if (i386_is_barrier(ins) || ins->is_volatile) { nstlf = 0u; continue; }

        if ((ins->op == MI_X64_MOV_MR || ins->op == MI_X64_MOV_MI) && ins->width == 4u &&
            ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == base_reg &&
            ins->ops[2].kind == MOP_IMM) {
            int64_t off = ins->ops[2].u.imm;
            MPReg   src = (ins->op == MI_X64_MOV_MR) ? ins->ops[0].u.preg : MREG_NONE;
            bool found = false;
            for (uint32_t k = 0u; k < nstlf; ) {
                int64_t diff = stlf[k].off - off;
                if (diff == 0) {
                    /* Previous store to same spill slot was NEVER read -> DEAD STORE! */
                    if (!stlf[k].used_since_store && stlf[k].store_idx != UINT32_MAX) {
                        insts[stlf[k].store_idx].op = MI_NOP;
                        insts[stlf[k].store_idx].op_count = 0u;
                    }
                    stlf[k].reg              = src;
                    stlf[k].store_idx        = j;
                    stlf[k].used_since_store = false;
                    found = true;
                    ++k;
                } else if (diff > -4 && diff < 4) {
                    /* Partially overlapping 4-byte stack store invalidates this entry. */
                    stlf[k] = stlf[--nstlf];
                } else {
                    ++k;
                }
            }
            if (!found) {
                uint32_t idx;
                if (nstlf < 24u) {
                    idx = nstlf++;
                } else {
                    memmove(&stlf[0], &stlf[1], 23u * sizeof(I386Stlf));
                    idx = 23u;
                }
                stlf[idx].off              = off;
                stlf[idx].reg              = src;
                stlf[idx].store_idx        = j;
                stlf[idx].used_since_store = false;
            }
            continue;
        }

        if (ins->op == MI_X64_MOV_MR || ins->op == MI_X64_MOV_MI || ins->op == MI_X64_MOVX_MR ||
            ins->op == MI_X64_MOV_MI_IDX || ins->op == MI_X64_MOVX_MR_IDX) {
            if (has_frame_addr || ins->ops[1].u.preg == base_reg) nstlf = 0u;
            continue;
        }

        if (ins->op == MI_X64_MOV_RM && ins->width == 4u &&
            ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == base_reg &&
            ins->ops[2].kind == MOP_IMM) {
            int64_t off = ins->ops[2].u.imm;
            MPReg   dst = ins->ops[0].u.preg;
            MPReg   hit = MREG_NONE;
            for (uint32_t k = 0u; k < nstlf; ++k) {
                if (stlf[k].off == off) {
                    if (stlf[k].reg != MREG_NONE) {
                        hit = stlf[k].reg;
                    } else {
                        stlf[k].used_since_store = true;
                    }
                    break;
                }
            }
            if (hit != MREG_NONE) {
                if (hit == dst) {
                    ins->op = MI_NOP; ins->op_count = 0u;
                } else {
                    *ins = minst_make_2(MI_X64_MOV_RR, 4u, ins->loc_idx,
                        mop_preg_def(dst), mop_preg_use(hit));
                }
            } else {
                /* Load from unknown or overlapping slot: mark all overlapping offsets as read (not dead). */
                for (uint32_t k = 0u; k < nstlf; ++k) {
                    int64_t diff = stlf[k].off - off;
                    if (diff > -4 && diff < 4) stlf[k].used_since_store = true;
                }
            }
        } else if (ins->op == MI_X64_MOV_RM || ins->op == MI_X64_MOVX_RM ||
                   ins->op == MI_X64_MOV_RM_IDX || ins->op == MI_X64_MOVX_RM_IDX) {
            if (has_frame_addr || ins->ops[1].u.preg == base_reg) {
                for (uint32_t k = 0u; k < nstlf; ++k) stlf[k].used_since_store = true;
            }
        }

        uint32_t wm = i386_gp_write_mask(ins);
        if (wm & base_bit) {
            nstlf = 0u;
        } else if (wm != 0u) {
            for (uint32_t k = 0u; k < nstlf; ++k) {
                if (stlf[k].reg != MREG_NONE &&
                    (wm & (1u << (x64_reg_num(stlf[k].reg) & 7u))) != 0u) {
                    stlf[k].reg = MREG_NONE;
                }
            }
        }
    }

    /* 3. Dead MOV_RI / MOV_RR / LEA elimination when overwritten before read (and flags not live). */
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP) continue;
        bool is_pure_mov = (ins->op == MI_X64_MOV_RR || ins->op == MI_X64_LEA ||
                            (ins->op == MI_X64_MOV_RI && ins->aux_id == 0u));
        bool is_xor_zero = (ins->op == MI_X64_MOV_RI && ins->aux_id == 1u);
        if (!is_pure_mov && !is_xor_zero) continue;
        MPReg d = ins->ops[0].u.preg;
        uint32_t dbit = 1u << (x64_reg_num(d) & 7u);
        bool dead = false;
        for (uint32_t k = j + 1u; k < len; ++k) {
            if (insts[k].op == MI_NOP) continue;
            if (is_xor_zero && pir_x86_inst_reads_flags(&insts[k])) break;
            if (i386_gp_read_mask(&insts[k]) & dbit) break;
            if (i386_gp_write_mask(&insts[k]) & dbit) { dead = true; break; }
            if (i386_is_barrier(&insts[k])) break;
        }
        if (dead) {
            ins->op = MI_NOP; ins->op_count = 0u;
        }
    }

    /* Compact MI_NOPs. */
    uint32_t w = 0u;
    for (uint32_t j = 0u; j < len; ++j) {
        if (insts[j].op != MI_NOP) insts[w++] = insts[j];
    }
    blk->insts.len = w;
}

/* Intra-block free-register spill bypass:
 * If `mov [base+off], r_src` at s_idx is loaded into `r_dst` at l_idx in the same block,
 * and `r_dst` is untouched between s_idx and l_idx, copy `mov r_dst, r_src` right after s_idx
 * and delete the reload at l_idx (letting the dead-spill-slot sweep delete the store too!). */
static void i386_bypass_temp_spills(MBlock *blk, MPReg base_reg, bool has_frame_addr) {
    uint32_t base_bit = 1u << (x64_reg_num(base_reg) & 7u);
    for (uint32_t s = 0u; s + 2u < blk->insts.len; ++s) {
        MInst *st = &blk->insts.data[s];
        if (st->op != MI_X64_MOV_MR || st->width != 4u || st->is_volatile) continue;
        if (st->ops[1].kind != MOP_PREG || st->ops[1].u.preg != base_reg || st->ops[2].kind != MOP_IMM) continue;
        int64_t off   = st->ops[2].u.imm;
        MPReg   r_src = st->ops[0].u.preg;

        uint32_t used_mask = 0u;
        for (uint32_t l = s + 1u; l < blk->insts.len && l <= s + 6u; ++l) {
            MInst *ins = &blk->insts.data[l];
            if (ins->op == MI_NOP) continue;
            if (i386_is_barrier(ins) || ins->is_volatile) break;
            if (ins->op == MI_X64_MOV_RM && ins->width == 4u &&
                ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == base_reg &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == off) {
                MPReg r_dst = ins->ops[0].u.preg;
                uint32_t dbit = 1u << (x64_reg_num(r_dst) & 7u);
                if (r_dst != base_reg && r_dst != X64_RSP && r_dst != r_src &&
                    (used_mask & dbit) == 0u) {
                    /* Delete reload at l, insert `mov r_dst, r_src` right after s! */
                    uint32_t loc = st->loc_idx;
                    MInst mv = minst_make_2(MI_X64_MOV_RR, 4u, loc,
                        mop_preg_def(r_dst), mop_preg_use(r_src));
                    /* Move [s+1 .. l-1] right by 1 into [s+2 .. l] (overwriting the deleted reload at l!). */
                    memmove(&blk->insts.data[s + 2u], &blk->insts.data[s + 1u],
                            (size_t)(l - (s + 1u)) * sizeof(MInst));
                    blk->insts.data[s + 1u] = mv;
                    break;
                }
            }
            if (ins->op == MI_X64_MOV_MI_IDX || ins->op == MI_X64_MOVX_MR_IDX) {
                if (has_frame_addr || (ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == base_reg)) {
                    break;
                }
            }
            if ((ins->op == MI_X64_MOV_MR || ins->op == MI_X64_MOV_MI || ins->op == MI_X64_MOVX_MR)) {
                int64_t iw = (ins->width > 0u) ? (int64_t)ins->width : 4;
                if (has_frame_addr || (ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == base_reg &&
                                       ins->ops[2].kind == MOP_IMM &&
                                       ins->ops[2].u.imm + iw > off && ins->ops[2].u.imm < off + 4)) {
                    break;
                }
            }
            uint32_t wm = i386_gp_write_mask(ins);
            if (wm & base_bit) break;
            used_mask |= i386_gp_read_mask(ins) | wm;
        }
    }
}

static bool i386_inst_writes_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_ADD_RR: case MI_X64_ADD_RI: case MI_X64_SUB_RR: case MI_X64_SUB_RI:
        case MI_X64_ADC_RR: case MI_X64_SBB_RR:
        case MI_X64_IMUL_RR: case MI_X64_IMUL_RRI: case MI_X64_MUL_1: case MI_X64_IMUL_1:
        case MI_X64_IDIV: case MI_X64_DIV:
        case MI_X64_AND_RR: case MI_X64_AND_RI: case MI_X64_OR_RR: case MI_X64_OR_RI:
        case MI_X64_XOR_RR: case MI_X64_XOR_RI: case MI_X64_NEG:
        case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI: case MI_X64_ROR_RI:
        case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL: case MI_X64_ROR_CL:
        case MI_X64_BSR: case MI_X64_BSF:
        case MI_X64_CMP_RR: case MI_X64_CMP_RI: case MI_X64_TEST_RR: case MI_X64_TEST_RI:
        case MI_X64_ALU_RM: case MI_X64_ALU_RM_IDX: case MI_X64_ALU_MI:
        case MI_X64_CMP_RM: case MI_X64_CMP_RM_IDX: case MI_X64_CMP_MI:
        case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_ATOMIC_CAS:
        case MI_X64_CALL: case MI_X64_CALL_IND:
            return true;
        case MI_X64_FP_RM: case MI_X64_FP_RM_IDX:
            return ins->aux_id == (uint32_t)MI_X64_UCOMISS ||
                   ins->aux_id == (uint32_t)MI_X64_UCOMISD;
        case MI_X64_ATOMIC_RMW:
            return (PirRmwOp)ins->aux_id != PIR_RMW_XCHG;
        case MI_X64_MOV_RI:
            return (uint32_t)ins->ops[1].u.imm == 0u && ins->aux_id == 1u;
        default:
            return false;
    }
}

static bool i386_inst_kills_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL:
        case MI_X64_ROR_CL: case MI_X64_ROR_RI:
            return false;
        case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI:
            return ((uint32_t)ins->ops[1].u.imm & 31u) != 0u;
        default:
            return i386_inst_writes_flags(ins);
    }
}

static bool i386_flags_live_after(const MBlock *blk, uint32_t pos,
                                  bool *out_needs_cf, bool *out_needs_of) {
    if (out_needs_cf) *out_needs_cf = false;
    if (out_needs_of) *out_needs_of = false;
    bool live = false;
    for (uint32_t k = pos + 1u; k < blk->insts.len; ++k) {
        const MInst *nx = &blk->insts.data[k];
        if (nx->op == MI_NOP) continue;
        if (pir_x86_inst_reads_flags(nx)) {
            live = true;
            if (nx->op == MI_X64_ADC_RR || nx->op == MI_X64_SBB_RR) {
                if (out_needs_cf) *out_needs_cf = true;
            } else {
                MCond cc = (nx->op == MI_X64_JCC)   ? nx->ops[0].u.cond
                         : (nx->op == MI_X64_SETCC) ? nx->ops[1].u.cond
                                                    : nx->ops[2].u.cond;
                if (cc == MCOND_CC || cc == MCOND_CS || cc == MCOND_HI || cc == MCOND_LS) {
                    if (out_needs_cf) *out_needs_cf = true;
                }
                if (cc == MCOND_VS || cc == MCOND_VC ||
                    cc == MCOND_LT || cc == MCOND_GE || cc == MCOND_LE || cc == MCOND_GT) {
                    if (out_needs_of) *out_needs_of = true;
                }
            }
            if ((!out_needs_cf || *out_needs_cf) && (!out_needs_of || *out_needs_of)) {
                return true;
            }
        }
        if (i386_inst_kills_flags(nx)) break;
        if (nx->op == MI_X64_JMP || nx->op == MI_X64_RET || nx->op == MI_X64_UD2 ||
            nx->op == MI_X64_SWITCH_TBL) break;
    }
    return live;
}

/* Post-RA flag/zero-idiom/inc-dec/branch-inversion pass (shared by asm and obj emitters). */
static void i386_post_ra_peephole(MFunc *mf) {
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);

    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        MBlock *blk = &mf->blocks.data[b];
        MPReg flags_reg = MREG_NONE;
        bool  flags_cf_of_zero = false;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            /* 1. Redundant `test r, r` elision when flags already match `test r, r`. */
            if (ins->op == MI_X64_TEST_RR && ins->ops[0].u.preg == ins->ops[1].u.preg &&
                flags_reg == ins->ops[0].u.preg) {
                bool needs_cf = false, needs_of = false;
                i386_flags_live_after(blk, j, &needs_cf, &needs_of);
                if (flags_cf_of_zero || (!needs_cf && !needs_of)) {
                    ins->op = MI_NOP;
                    ins->op_count = 0u;
                    continue;
                }
            }

            /* 2. Zero-idiom `xor reg, reg` when flags aren't live. */
            if (ins->op == MI_X64_MOV_RI && (uint32_t)ins->ops[1].u.imm == 0u && ins->aux_id == 0u) {
                if (!i386_flags_live_after(blk, j, NULL, NULL)) {
                    ins->aux_id = 1u;
                    flags_reg = ins->ops[0].u.preg;
                    flags_cf_of_zero = true;
                    continue;
                }
            }

            /* 3. `inc`/`dec` (aux_id=1) for ADD_RI/SUB_RI +/-1 (when CF not needed)
             *    and LEA [r +/- 1] (when flags not live). */
            if ((ins->op == MI_X64_ADD_RI || ins->op == MI_X64_SUB_RI) &&
                (ins->ops[1].u.imm == 1 || ins->ops[1].u.imm == -1)) {
                bool needs_cf = false;
                i386_flags_live_after(blk, j, &needs_cf, NULL);
                if (!needs_cf) {
                    ins->aux_id = 1u;
                    flags_reg = ins->ops[0].u.preg;
                    flags_cf_of_zero = false;
                    continue;
                }
            }
            if (ins->op == MI_X64_LEA && ins->aux_id == 0u &&
                ins->ops[0].u.preg == ins->ops[1].u.preg &&
                (ins->ops[2].u.imm == 1 || ins->ops[2].u.imm == -1)) {
                if (!i386_flags_live_after(blk, j, NULL, NULL)) {
                    MPReg d = ins->ops[0].u.preg;
                    int64_t imm = ins->ops[2].u.imm;
                    *ins = minst_make_2(MI_X64_ADD_RI, 4u, ins->loc_idx,
                                        mop_preg_defuse(d), mop_imm(imm));
                    ins->aux_id = 1u;
                    flags_reg = d;
                    flags_cf_of_zero = false;
                    continue;
                }
            }

            /* Update flags_reg tracking. */
            if (ins->op == MI_X64_AND_RR || ins->op == MI_X64_AND_RI ||
                ins->op == MI_X64_OR_RR  || ins->op == MI_X64_OR_RI  ||
                ins->op == MI_X64_XOR_RR || ins->op == MI_X64_XOR_RI ||
                ((ins->op == MI_X64_ALU_RM || ins->op == MI_X64_ALU_RM_IDX) &&
                 (ins->aux_id == (uint32_t)MI_X64_AND_RR ||
                  ins->aux_id == (uint32_t)MI_X64_OR_RR  ||
                  ins->aux_id == (uint32_t)MI_X64_XOR_RR))) {
                flags_reg = ins->ops[0].u.preg;
                flags_cf_of_zero = true;
            } else if (ins->op == MI_X64_TEST_RR && ins->ops[0].u.preg == ins->ops[1].u.preg) {
                flags_reg = ins->ops[0].u.preg;
                flags_cf_of_zero = true;
            } else if (ins->op == MI_X64_ADD_RR || ins->op == MI_X64_ADD_RI ||
                       ins->op == MI_X64_SUB_RR || ins->op == MI_X64_SUB_RI ||
                       ((ins->op == MI_X64_ALU_RM || ins->op == MI_X64_ALU_RM_IDX) &&
                        (ins->aux_id == (uint32_t)MI_X64_ADD_RR ||
                         ins->aux_id == (uint32_t)MI_X64_SUB_RR))) {
                flags_reg = ins->ops[0].u.preg;
                flags_cf_of_zero = false;
            } else if (i386_inst_writes_flags(ins)) {
                flags_reg = MREG_NONE;
                flags_cf_of_zero = false;
            } else if (flags_reg != MREG_NONE) {
                for (uint8_t o = 0u; o < ins->op_count; ++o) {
                    if (ins->ops[o].kind == MOP_PREG && ins->ops[o].is_def &&
                        ins->ops[o].u.preg == flags_reg) {
                        flags_reg = MREG_NONE;
                        flags_cf_of_zero = false;
                        break;
                    }
                }
            }
        }

        /* Compact MI_NOPs out of block so branch-inversion sees adjacent JCC + JMP. */
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) blk->insts.data[wpos++] = blk->insts.data[j];
        }
        blk->insts.len = wpos;

        /* 4. Branch inversion for trailing JCC + JMP pair. */
        if (blk->insts.len >= 2u) {
            MInst *jcc = &blk->insts.data[blk->insts.len - 2u];
            MInst *jmp = &blk->insts.data[blk->insts.len - 1u];
            if (jcc->op == MI_X64_JCC && jmp->op == MI_X64_JMP) {
                uint32_t t_raw = jcc->ops[1].u.block_id;
                uint32_t f_raw = jmp->ops[0].u.block_id;
                uint32_t t_r = blk_redir ? blk_redir[t_raw] : t_raw;
                uint32_t f_r = blk_redir ? blk_redir[f_raw] : f_raw;
                uint32_t nl  = next_live ? next_live[b] : nb;
                if (t_r == nl || (f_r != nl && f_r <= b && t_r > b)) {
                    jcc->ops[0].u.cond     = pir_asm_invert_cond(jcc->ops[0].u.cond);
                    jcc->ops[1].u.block_id = f_raw;
                    jmp->ops[0].u.block_id = t_raw;
                }
            }
        }
    }

    free(next_live);
    free(blk_redir);
    free(blk_skip);
}

bool pir_i386_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 0. Reclaim edi from standalone slot-to-slot copies (`MI_LOAD_SLOT edi; MI_STORE_SLOT edi`)
     *    when esi is dead right after, freeing edi for hot loop spill-slot promotion! */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            MInst *a = &blk->insts.data[j];
            MInst *c = &blk->insts.data[j + 1u];
            if (a->op == MI_LOAD_SLOT && c->op == MI_STORE_SLOT &&
                !a->is_volatile && !c->is_volatile &&
                a->ops[0].kind == MOP_PREG && a->ops[0].u.preg == X64_RDI &&
                c->ops[0].kind == MOP_PREG && c->ops[0].u.preg == X64_RDI &&
                i386_reg_dead_after_in_blk(blk->insts.data, blk->insts.len, j + 1u, X64_RDI, false) &&
                i386_reg_dead_after_in_blk(blk->insts.data, blk->insts.len, j + 1u, X64_RSI, false)) {
                a->ops[0].u.preg = X64_RSI;
                c->ops[0].u.preg = X64_RSI;
                j++;
            }
        }
    }

    /* 1. Scan all instructions for any use/def of callee-saved GP regs (ebx, esi, edi),
     *    and determine omit_fp eligibility early so we know if ebp is free for promotion! */
    uint32_t cs_mask = mf->used_callee_gp_mask;
    bool has_frame_addr = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_FRAME_ADDR) has_frame_addr = true;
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

    uint32_t max_slot_al = 1u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        if (mf->slots.data[s].align > max_slot_al) max_slot_al = mf->slots.data[s].align;
    }
    bool omit_fp = (!mf->has_calls && !mf->has_alloca_dyn && !mf->is_variadic && max_slot_al <= 4u);

    /* 1b. Spill-slot promotion to free ebp (when omit_fp) & unused edi, plus read-only inarg remapping! */
    bool edi_promoted = false;
    uint32_t ns = mf->slots.len;
    uint32_t nb = mf->blocks.len;
    uint8_t *slot_used = ns ? (uint8_t *)calloc(ns, sizeof(uint8_t)) : NULL;
    if (ns && !slot_used) abort();
    for (uint32_t s = 0u; s < ns; ++s) {
        if (!mf->slots.data[s].is_spill) slot_used[s] = 1u;
    }

    if (ns > 0u && nb > 0u) {
        uint32_t *blk_w       = (uint32_t *)calloc(nb, sizeof(uint32_t));
        uint8_t  *elig        = (uint8_t *)calloc(ns, sizeof(uint8_t));
        uint32_t *s_w         = (uint32_t *)calloc(ns, sizeof(uint32_t));
        uint32_t *s_writes    = (uint32_t *)calloc(ns, sizeof(uint32_t));
        uint8_t  *s_is_inarg  = (uint8_t *)calloc(ns, sizeof(uint8_t));
        int64_t  *s_inarg_off = (int64_t *)calloc(ns, sizeof(int64_t));
        MPReg    *promo       = (MPReg *)malloc(ns * sizeof(MPReg));
        if (!blk_w || !elig || !s_w || !s_writes || !s_is_inarg || !s_inarg_off || !promo) abort();

        i386_compute_blk_weights(mf, blk_w);
        for (uint32_t s = 0u; s < ns; ++s) {
            elig[s]  = (mf->slots.data[s].is_spill && mf->slots.data[s].size == 4u) ? 1u : 0u;
            promo[s] = MREG_NONE;
        }

        for (uint32_t b = 0u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t bw = blk_w[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_FRAME_ADDR && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    if (sid < ns) { elig[sid] = 0u; slot_used[sid] = 1u; }
                } else if (ins->op == MI_LOAD_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    int64_t extra = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
                    bool is_fp = (ins->ops[0].kind == MOP_PREG && x64_is_fp_preg(ins->ops[0].u.preg));
                    if (sid < ns) {
                        if (ins->width != 4u || extra != 0 || is_fp || ins->is_volatile) elig[sid] = 0u;
                        else s_w[sid] += bw;
                    }
                } else if (ins->op == MI_STORE_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    int64_t extra = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
                    bool is_fp = (ins->ops[0].kind == MOP_PREG && x64_is_fp_preg(ins->ops[0].u.preg));
                    if (sid < ns) {
                        if (ins->width != 4u || extra != 0 || is_fp || ins->is_volatile ||
                            ins->ops[0].kind != MOP_PREG) {
                            elig[sid] = 0u;
                        } else {
                            s_writes[sid]++;
                            s_w[sid] += bw;
                            if (b == 0u && s_writes[sid] == 1u && j > 0u) {
                                const MInst *pr = &blk->insts.data[j - 1u];
                                if (pr->op == MI_LOAD_INARG && pr->width == 4u &&
                                    pr->ops[0].kind == MOP_PREG &&
                                    pr->ops[0].u.preg == ins->ops[0].u.preg) {
                                    s_is_inarg[sid]  = 1u;
                                    s_inarg_off[sid] = pr->ops[1].u.imm;
                                }
                            } else {
                                s_is_inarg[sid] = 0u;
                            }
                        }
                    }
                }
            }
        }

        /* Promote hottest 4B spill slot to ebp (if omit_fp), and 2nd hottest to edi (if unused!). */
        MPReg cands[2];
        uint32_t ncands = 0u;
        if (omit_fp) cands[ncands++] = X64_RBP;
        if ((cs_mask & (1u << x64_reg_num(X64_RDI))) == 0u) cands[ncands++] = X64_RDI;

        for (uint32_t ci = 0u; ci < ncands; ++ci) {
            uint32_t best = UINT32_MAX, best_sc = 3u;
            for (uint32_t s = 0u; s < ns; ++s) {
                if (elig[s] && promo[s] == MREG_NONE && s_w[s] > best_sc) {
                    best_sc = s_w[s]; best = s;
                }
            }
            if (best == UINT32_MAX) break;
            promo[best] = cands[ci];
            if (cands[ci] == X64_RDI) edi_promoted = true;
            s_is_inarg[best] = 0u;
            cs_mask |= (1u << x64_reg_num(cands[ci]));
        }

        for (uint32_t s = 0u; s < ns; ++s) {
            if (!elig[s] || promo[s] != MREG_NONE || s_writes[s] != 1u) s_is_inarg[s] = 0u;
        }

        /* Rewrite promoted slots and read-only inarg spill slots. */
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_STORE_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    if (sid < ns && s_is_inarg[sid]) {
                        MPReg sr = ins->ops[0].u.preg;
                        ins->op = MI_NOP; ins->op_count = 0u;
                        if (j > 0u && blk->insts.data[j - 1u].op == MI_LOAD_INARG &&
                            blk->insts.data[j - 1u].ops[0].u.preg == sr &&
                            i386_reg_dead_after_in_blk(blk->insts.data, blk->insts.len, j, sr, edi_promoted)) {
                            blk->insts.data[j - 1u].op = MI_NOP;
                            blk->insts.data[j - 1u].op_count = 0u;
                        }
                    } else if (sid < ns && promo[sid] != MREG_NONE) {
                        *ins = minst_make_2(MI_COPY, 4u, ins->loc_idx,
                            mop_preg_def(promo[sid]), mop_preg_use(ins->ops[0].u.preg));
                    } else if (sid < ns) {
                        slot_used[sid] = 1u;
                    }
                } else if (ins->op == MI_LOAD_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    if (sid < ns && s_is_inarg[sid]) {
                        *ins = minst_make_2(MI_LOAD_INARG, 4u, ins->loc_idx,
                            ins->ops[0], mop_imm(s_inarg_off[sid]));
                    } else if (sid < ns && promo[sid] != MREG_NONE) {
                        *ins = minst_make_2(MI_COPY, 4u, ins->loc_idx,
                            mop_preg_def(ins->ops[0].u.preg), mop_preg_use(promo[sid]));
                    } else if (sid < ns) {
                        slot_used[sid] = 1u;
                    }
                }
            }
        }

        free(blk_w); free(elig); free(s_w); free(s_writes);
        free(s_is_inarg); free(s_inarg_off); free(promo);
    }

    mf->used_callee_gp_mask = cs_mask;

    static const MPReg CS_CAND[4] = { X64_RBX, X64_RSI, X64_RDI, X64_RBP };
    MPReg cs_gp[4];
    uint32_t n_cs_gp = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (CS_CAND[i] == X64_RBP && !omit_fp) continue;
        if ((cs_mask & (1u << x64_reg_num(CS_CAND[i]))) != 0u) {
            cs_gp[n_cs_gp++] = CS_CAND[i];
        }
    }

    MPReg base_reg = omit_fp ? X64_RSP : X64_RBP;

    uint64_t cur = 0u;
    int64_t cs_gp_off[4] = { 0, 0, 0, 0 };
    uint64_t inarg_base = 8u; /* [ebp + 8] above saved ebp + return eip */

    if (omit_fp) {
        /* Lay out only live slots at positive offsets from esp: [esp + 0 .. local_frame_size - 1]. */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                if (slot_used && !slot_used[s]) continue;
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
                if (slot_used && !slot_used[s]) continue;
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
    free(slot_used);

    /* Plan multi-return epilogue tail-merging: when a full epilogue (excluding `ret`) has >= 3
     * instructions and >= 2 uniform MI_X64_RET sites (identical width and aux_id) require it,
     * emit ONE shared epilogue block at the end of the function and branch to it with `jmp`. */
    uint32_t orig_nblks        = mf->blocks.len;
    uint32_t shared_epi_blk    = UINT32_MAX;
    uint8_t  shared_ret_width  = 0u;
    uint32_t shared_ret_aux_id = 0u;
    if (orig_nblks > 0u) {
        MInstVec tmp_epi = {0};
        emit_i386_epilogue(&tmp_epi, mf, omit_fp, cs_gp, n_cs_gp, cs_gp_off, 0u);
        uint32_t epi_len = tmp_epi.len;
        PIR_VEC_FREE(&tmp_epi);

        uint32_t n_ret = 0u;
        bool ret_uniform = true;
        for (uint32_t b = 0u; b < orig_nblks; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_X64_RET) {
                    if (n_ret == 0u) {
                        shared_ret_width  = ins->width;
                        shared_ret_aux_id = ins->aux_id;
                    } else if (ins->width != shared_ret_width ||
                               ins->aux_id != shared_ret_aux_id) {
                        ret_uniform = false;
                    }
                    n_ret++;
                }
            }
        }
        if (ret_uniform && epi_len >= 3u && n_ret >= 2u) {
            shared_epi_blk = orig_nblks;
        }
    }

    /* 3. Rewrite every block: prepend prologue in block 0, expand pseudos, emit epilogue before RET. */
    for (uint32_t b = 0u; b < orig_nblks; ++b) {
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
                uint32_t o0 = out.len;
                emit_i386_mem(&out, true, dst, base_reg, off, ins.width, ins.is_signed, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                uint32_t o0 = out.len;
                if (ins.ops[0].kind == MOP_IMM) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MI, ins.width, loc,
                        mop_imm(ins.ops[0].u.imm), mop_preg_use(base_reg), mop_imm(off)));
                } else {
                    emit_i386_mem(&out, false, ins.ops[0].u.preg, base_reg, off, ins.width, false, loc);
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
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
                if (shared_epi_blk != UINT32_MAX) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_JMP, 0u, loc, mop_block(shared_epi_blk)));
                    continue;
                }
                emit_i386_epilogue(&out, mf, omit_fp, cs_gp, n_cs_gp, cs_gp_off, loc);
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        i386_peephole_block(blk, base_reg, has_frame_addr, edi_promoted);
        i386_bypass_temp_spills(blk, base_reg, has_frame_addr);
        i386_peephole_block(blk, base_reg, has_frame_addr, edi_promoted);
    }

    if (shared_epi_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_blk;
        eb.label = "epilogue";
        emit_i386_epilogue(&eb.insts, mf, omit_fp, cs_gp, n_cs_gp, cs_gp_off, 0u);
        MInst ret_ins = minst_make(MI_X64_RET, shared_ret_width, 0u);
        ret_ins.aux_id = shared_ret_aux_id;
        PIR_VEC_PUSH(&eb.insts, ret_ins);
        PIR_VEC_PUSH(&mf->blocks, eb);
    }

    /* 4. Whole-function dead spill-slot store elimination!
     *    After STLF forwarding, any spill slot with ZERO remaining loads in the entire function
     *    cannot be observed; delete every store to it (and run a final dead-def sweep!). */
    if (!has_frame_addr && omit_fp && mf->local_frame_size > 0u && mf->local_frame_size <= 4096u) {
        uint32_t max_off = (uint32_t)mf->local_frame_size;
        uint8_t *off_is_spill = (uint8_t *)calloc(max_off, sizeof(uint8_t));
        uint8_t *off_read     = (uint8_t *)calloc(max_off, sizeof(uint8_t));
        if (!off_is_spill || !off_read) abort();

        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            if (mf->slots.data[s].is_spill && mf->slots.data[s].size == 4u &&
                mf->slots.data[s].fp_offset >= 0 &&
                (uint64_t)mf->slots.data[s].fp_offset < max_off) {
                off_is_spill[(uint32_t)mf->slots.data[s].fp_offset] = 1u;
            }
        }
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if ((ins->op == MI_X64_MOV_RM || ins->op == MI_X64_MOVX_RM || ins->op == MI_X64_LEA) &&
                    ins->op_count >= 3u && ins->ops[1].kind == MOP_PREG &&
                    ins->ops[1].u.preg == base_reg && ins->ops[2].kind == MOP_IMM) {
                    int64_t off = ins->ops[2].u.imm;
                    if (off >= 0 && (uint64_t)off < max_off) off_read[(uint32_t)off] = 1u;
                }
            }
        }
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            bool any_del = false;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if ((ins->op == MI_X64_MOV_MR || ins->op == MI_X64_MOV_MI || ins->op == MI_X64_MOVX_MR) &&
                    ins->width == 4u && !ins->is_volatile && ins->ops[1].kind == MOP_PREG &&
                    ins->ops[1].u.preg == base_reg && ins->ops[2].kind == MOP_IMM) {
                    int64_t off = ins->ops[2].u.imm;
                    if (off >= 0 && (uint64_t)off < max_off &&
                        off_is_spill[(uint32_t)off] && !off_read[(uint32_t)off]) {
                        ins->op = MI_NOP; ins->op_count = 0u;
                        any_del = true;
                    }
                }
            }
            if (any_del) {
                uint32_t w = 0u;
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    if (blk->insts.data[j].op != MI_NOP) blk->insts.data[w++] = blk->insts.data[j];
                }
                blk->insts.len = w;
                i386_peephole_block(blk, base_reg, has_frame_addr, edi_promoted);
            }
        }
        free(off_is_spill);
        free(off_read);
    }

    X86FoldCfg fold_cfg = {
        .is_64               = false,
        .allow_rip_sym       = false,
        .use_vex             = false,
        .allow_test_mi       = false,
        .scr_gp_mask         = (1u << (x64_reg_num(I386_SCRATCH_GP0) & 7u)) |
                               (edi_promoted ? 0u : (1u << (x64_reg_num(I386_SCRATCH_GP1) & 7u))),
        .scr_fp_mask         = (1u << (x64_reg_num(I386_SCRATCH_FP0) & 7u)) |
                               (1u << (x64_reg_num(I386_SCRATCH_FP1) & 7u)) |
                               (1u << (x64_reg_num(I386_SCRATCH_FP2) & 7u)),
        .caller_clob_gp_mask = 0u,
        .caller_clob_fp_mask = 0u,
    };
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        x86_cisc_fold_block(&mf->blocks.data[b], &fold_cfg);
    }

    static const PirMirTailDupOps I386_TAIL_DUP_OPS = {
        .op_jmp                = MI_X64_JMP,
        .op_switch_tbl         = MI_X64_SWITCH_TBL,
        .is_forbidden_disp     = pir_x86_td_forbid_disp,
        .is_forbidden_guard    = pir_x86_td_forbid_guard,
        .is_cond_br            = pir_x86_td_is_cond_br,
        .invert_cond_br        = pir_x86_td_invert_cond_br,
        .max_disp_insts        = 14u,
        .max_guard_insts       = 5u,
        .max_func_cloned_insts = 1024u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &I386_TAIL_DUP_OPS);
    i386_post_ra_peephole(mf);

    return true;
}
