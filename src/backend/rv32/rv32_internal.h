/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_RV32_INTERNAL_H
#define PIR_BACKEND_RV32_INTERNAL_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

static inline bool rv32_sym_is_simple(const char *s) {
    if (!s || s[0] == '\0') return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_' || c0 == '.')) {
        return false;
    }
    size_t n = 1u;
    for (; s[n] != '\0'; ++n) {
        unsigned char c = (unsigned char)s[n];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$')) {
            return false;
        }
    }
    /* Avoid short names that could collide with RISC-V register mnemonics (e.g. a0, s10, ft11). */
    return n > 4u;
}

static inline uint32_t rv32_li_words(int64_t imm) {
    int32_t v = (int32_t)imm;
    if ((v >= -2048 && v <= 2047) || (((uint32_t)v & 0xFFFu) == 0u)) {
        return 1u;
    }
    return 2u;
}

static inline uint32_t rv32_max_inst_words(const MInst *ins, bool bcc_relaxed) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_MV:
            if (ins->op_count == 5u) {
                if (ins->aux_id == 0u && ins->ops[1].kind == MOP_PREG &&
                    ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    return 0u;
                }
                if (ins->ops[1].kind == MOP_IMM) {
                    return 1u + rv32_li_words(ins->ops[1].u.imm);
                }
                return 2u;
            }
            return (ins->ops[0].u.preg == ins->ops[1].u.preg) ? 0u : 1u;
        case MI_RV32_FMV_RR:
            return (ins->ops[0].u.preg == ins->ops[1].u.preg) ? 0u : 1u;
        case MI_RV32_FENCE:
            return (ins->aux_id == (uint32_t)PIR_ORDER_NONE ||
                    ins->aux_id == (uint32_t)PIR_ORDER_RELAXED) ? 0u : 1u;
        case MI_RV32_ATOMIC_CAS:
            return (ins->width == 4u) ? 8u : 24u;
        case MI_RV32_ATOMIC_RMW:
            return (ins->width == 4u) ? 5u : 20u;
        case MI_RV32_SWITCH_TBL:
            return bcc_relaxed ? 14u : 13u;
        case MI_RV32_TLS_ADDR:
            return 3u;
        case MI_RV32_CALL:
            return (ins->ops[0].kind == MOP_SYM && rv32_sym_is_simple(ins->ops[0].u.sym.name))
                   ? 2u : 3u;
        case MI_RV32_LI:
            return rv32_li_words(ins->ops[1].u.imm);
        case MI_RV32_SYM_ADDR:
            return 2u;
        case MI_RV32_LOAD_IMM_F64:
            return (ins->ops[1].u.imm == 0) ? 1u : 2u;
        case MI_RV32_BCC:
            return bcc_relaxed ? 2u : 1u;
        default:
            return 1u;
    }
}

static inline bool rv32_branch_needs_relax(bool force_relax, const uint64_t *blk_est_word,
                                           const uint64_t *blk_term_word,
                                           uint32_t cur_blk, uint32_t tgt_blk, uint32_t nblocks) {
    if (force_relax || !blk_est_word || cur_blk >= nblocks || tgt_blk >= nblocks) {
        return true;
    }
    uint64_t dist;
    if (tgt_blk > cur_blk) {
        uint64_t from = blk_term_word ? blk_term_word[cur_blk] : blk_est_word[cur_blk];
        dist = (blk_est_word[tgt_blk] > from) ? (blk_est_word[tgt_blk] - from) : 0u;
    } else {
        dist = blk_est_word[cur_blk + 1u] - blk_est_word[tgt_blk];
    }
    /* B-type range is [-4096, +4094] bytes (1023.5 words); 1016 words leaves 30B headroom. */
    return dist > 1016u;
}

static inline void rv32_est_pass(const MFunc *mf, const uint32_t *blk_redir, const bool *blk_skip,
                                 const uint64_t *prev_est, const uint64_t *prev_term,
                                 bool all_relaxed, uint64_t *out_est, uint64_t *out_term) {
    uint32_t nb = mf->blocks.len;
    uint64_t total = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        out_est[b]  = total;
        out_term[b] = total;
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;
        const MBlock *blk = &mf->blocks.data[b];
        bool seen_term = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (j + 1u == blk->insts.len && ins->op == MI_RV32_J &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK) {
                uint32_t bid = ins->ops[0].u.block_id;
                uint32_t tgt = (blk_redir && bid < nb) ? blk_redir[bid] : bid;
                if (tgt == next_live) continue;
            }
            bool is_br = (ins->op == MI_RV32_BCC || ins->op == MI_RV32_SWITCH_TBL);
            if ((is_br || ins->op == MI_RV32_J) && !seen_term) {
                out_term[b] = total;
                seen_term = true;
            }
            bool rel = all_relaxed;
            if (!rel && is_br && prev_est != NULL) {
                uint32_t raw_tgt = (ins->op == MI_RV32_BCC)
                                   ? ins->ops[3].u.block_id
                                   : ins->ops[2].u.block_id;
                uint32_t tgt = (blk_redir && raw_tgt < nb) ? blk_redir[raw_tgt] : raw_tgt;
                rel = rv32_branch_needs_relax(false, prev_est, prev_term, b, tgt, nb);
            }
            total += rv32_max_inst_words(ins, rel);
        }
        if (!seen_term) out_term[b] = total;
    }
    out_est[nb]  = total;
    out_term[nb] = total;
}

static inline void rv32_build_blk_est_words(const MFunc *mf, const uint32_t *blk_redir,
                                            const bool *blk_skip,
                                            uint64_t *blk_est_word, uint64_t *blk_term_word) {
    uint32_t nb = mf->blocks.len;
    rv32_est_pass(mf, blk_redir, blk_skip, NULL, NULL, false, blk_est_word, blk_term_word);
    if (blk_est_word[nb] <= 1016u) {
        /* Whole function fits inside B-type range; no branch can possibly relax. */
        return;
    }
    uint64_t *tmp_est  = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    uint64_t *tmp_term = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!tmp_est || !tmp_term) abort();
    bool converged = false;
    for (uint32_t iter = 0u; iter < 6u; ++iter) {
        rv32_est_pass(mf, blk_redir, blk_skip, blk_est_word, blk_term_word, false, tmp_est, tmp_term);
        if (tmp_est[nb] == blk_est_word[nb]) {
            converged = true;
            break;
        }
        for (uint32_t b = 0u; b <= nb; ++b) {
            blk_est_word[b]  = tmp_est[b];
            blk_term_word[b] = tmp_term[b];
        }
    }
    if (!converged) {
        rv32_est_pass(mf, blk_redir, blk_skip, NULL, NULL, true, blk_est_word, blk_term_word);
    }
    free(tmp_est);
    free(tmp_term);
}

#endif /* PIR_BACKEND_RV32_INTERNAL_H */
