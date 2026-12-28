/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_ASM_COMMON_H
#define PIR_BACKEND_ASM_COMMON_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "backend/backend.h"
#include "backend/mir.h"
#include "ir/ir.h"

typedef bool (*PirAsmNeedsQuoteFn)(const char *name);

typedef enum {
    PIR_OBJ_ELF = 0,
    PIR_OBJ_MACHO,
    PIR_OBJ_COFF
} PirObjFormat;

typedef struct {
    uint32_t last_loc;
    bool     emitted_any;
} PirDwarfLocState;

PirObjFormat pir_asm_obj_format(const PirTargetSpec *target);
bool         pir_asm_is_macho(const PirTargetSpec *target);
const char  *pir_asm_lbl_pfx(const PirTargetSpec *target);
const char  *pir_asm_elf_type_pfx(const PirTargetSpec *target);
uint32_t     pir_asm_log2_align(uint32_t align);
MCond        pir_asm_invert_cond(MCond c);

static inline MCond pir_cond_swap(MCond c) {
    switch (c) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GT: return MCOND_LT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_LS: return MCOND_CS;
        case MCOND_HI: return MCOND_CC;
        case MCOND_CS: return MCOND_LS;
        case MCOND_EQ: case MCOND_NE:
        case MCOND_MI: case MCOND_PL:
        case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return c;
    }
    return c;
}

/* Stream an assembly symbol (with target prefix and optional suffix), quoting if
 * required by syntax, leading digits/dot/dollar, or arch_needs_quote. */
void pir_asm_emit_sym(FILE *out, const PirTargetSpec *target,
                      const char *name, const char *suffix,
                      PirAsmNeedsQuoteFn arch_needs_quote);

/* Emit linkage directives (.globl, .weak_definition / .weak) for a defined symbol. */
void pir_asm_emit_linkage(FILE *out, const PirTargetSpec *target,
                          PirLinkage linkage, const char *name,
                          PirAsmNeedsQuoteFn arch_needs_quote);

/* Emit section directive for functions or globals (Mach-O & ELF). */
void pir_asm_emit_section_directive(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                    const char *custom_sec, PirGlobalSeg seg,
                                    bool has_reloc, bool is_zero, bool is_func);

/* Map an ELF-style custom section name (without ',') to Mach-O SEGMENT,section[,type].
 * Returns true if matched; *out_type may be NULL for regular/default type. */
bool pir_asm_map_elf_to_macho_sec(const char *name, bool is_exec, bool is_write, bool is_nobits,
                                  const char **out_seg, const char **out_sec, const char **out_type);

/* Emit DWARF .file directives and deduped .loc. */
void     pir_asm_emit_dwarf_files(FILE *out, const PirModule *mod);
void     pir_asm_emit_dwarf_loc(FILE *out, const PirModule *mod, const PirFunction *fn,
                                PirDwarfLocState *st, uint32_t loc_idx);

/* Emit shared function header/footer directives (.section, linkage, .type/.size, CFI, labels). */
void pir_asm_emit_func_prologue(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                const MFunc *mf, uint32_t p2align, const char *elf_type_pfx,
                                PirAsmNeedsQuoteFn arch_needs_quote);
void pir_asm_emit_func_epilogue(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                const MFunc *mf, PirAsmNeedsQuoteFn arch_needs_quote);

/* Build cycle-safe, path-compressed empty trampoline block redirection tables. */
void pir_asm_build_blk_redir(const MFunc *mf, MOpcode jmp_op,
                             uint32_t **out_redir, bool **out_skip);

/* Precompute next live (blk_redir[k] == k) block index > b for every block in O(B).
 * Entries with no subsequent live block receive mf->blocks.len. */
void pir_asm_build_next_live(const MFunc *mf, const uint32_t *blk_redir,
                             uint32_t **out_next_live);

/* Compute per-block log2 code alignment (0 = none, 4 = 16B, 5 = 32B) for tight
 * innermost natural-loop headers using exact CFG dominator verification, jump-table
 * exclusion, and a per-function dispatcher budget. Caller must free() the returned array. */
uint8_t *pir_asm_find_align_loops(const MFunc *mf, const uint32_t *blk_redir,
                                  const bool *blk_skip, uint32_t max_loop_insts,
                                  bool allow_vec32);

typedef struct {
    uint32_t last_idx;
    uint32_t prev_idx;
    bool     skip_last_jmp;
    bool     invert_br;
    uint32_t inv_tgt_blk;
} PirAsmTailPlan;

/* Plan fallthrough JMP elision & conditional branch inversion for MI_AVR_* blocks. */
PirAsmTailPlan pir_asm_plan_block_tail(const MBlock *blk, const uint32_t *blk_redir,
                                       uint32_t next_b, uint32_t nb);

typedef enum {
    PIR_CMP_NORMAL = 0,
    PIR_CMP_ALWAYS_TRUE,
    PIR_CMP_ALWAYS_FALSE
} PirCmpImmKind;

/* Normalize 8/16-bit immediate comparisons to {EQ, NE, LT, GE, CC, CS} or constant bool. */
PirCmpImmKind pir_asm_norm_cmp_imm16(MCond cc, uint8_t w, uint16_t raw_imm,
                                     MCond *out_cc, uint16_t *out_imm);

/* Emit PC-relative switch jump tables following a function body. */
void pir_asm_emit_jtables(FILE *out, const PirTargetSpec *target, const MFunc *mf,
                          const uint32_t *blk_redir);

/* Emit per-function unwind table (<lp>UW_<fn_index>) shared by ARM64 & x86-64. */
void pir_asm_emit_unwind_table(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                               const uint32_t *lpads, uint32_t lpad_count);

/* Emit all non-extern module globals (data, rodata, bss, TLS). */
bool pir_asm_emit_globals(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                          PirAsmNeedsQuoteFn arch_needs_quote);

/* Emit Mach-O DWARF CU footer + .subsections_via_symbols, or ELF .note.GNU-stack. */
bool pir_asm_emit_module_footer(FILE *out, const PirModule *mod, const PirTargetSpec *target);

/* Fail-fast diagnostic when a target asm emitter sees an unsupported MIR opcode. */
void pir_asm_unexpected_op(const char *arch_name, MOpcode op);

typedef enum {
    PIR_CV_LOC_NONE = 0,
    PIR_CV_LOC_FP_REL,
    PIR_CV_LOC_REG
} PirCvLocKind;

typedef struct {
    uint8_t      dwarf_expr[64];
    uint8_t      dwarf_len;
    PirCvLocKind cv_kind;
    int32_t      cv_fp_off;
    uint16_t     cv_reg;
    bool         has_pieces;
    bool         cv_large_func;
} PirResolvedVarLoc;

/* Standard emitter base context (embed as first field of arch-specific ctx or use directly). */
typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
    PirAsmNeedsQuoteFn   needs_quote;
    const char          *header_prefix;
    const char          *header_suffix;
    bool                 header_emit_text_sec;
    PirResolvedVarLoc   *var_locs;
    uint32_t             var_locs_len;
} PirAsmBaseCtx;

void pir_asm_std_emitter_setup(PirCodeEmitter *em, PirAsmBaseCtx *base,
                               FILE *out, const PirTargetSpec *target,
                               PirAsmNeedsQuoteFn needs_quote,
                               bool (*emit_func)(PirCodeEmitter *, const PirModule *, const MFunc *));
bool pir_asm_std_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target);
bool pir_asm_std_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target);
bool pir_asm_std_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target);

/* Emit all non-skipped MIR blocks with labels, DWARF .loc, and fallthrough jump elision.
 * use_bb_label: true => "<lp>BB<fn>_<b>:", false => "<lp>F<fn>_B<b>:".
 * Pass jmp_op == MI_NOP to disable fallthrough jump elision. */
typedef void (*PirAsmEmitInstFn)(void *ctx, const MFunc *mf, const MInst *ins);

void pir_asm_emit_blocks(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                         const MFunc *mf, const uint32_t *blk_redir, const bool *blk_skip,
                         MOpcode jmp_op, bool use_bb_label,
                         PirAsmEmitInstFn emit_inst, void *ctx);
void pir_asm_emit_blocks_tracked(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                 const MFunc *mf, const uint32_t *blk_redir, const bool *blk_skip,
                                 MOpcode jmp_op, bool use_bb_label,
                                 PirAsmEmitInstFn emit_inst, void *ctx, uint32_t *cur_blk_out);

/* Reusable deduplicating literal pool for FP/integer constants. */
typedef struct {
    uint64_t bits;
    uint8_t  width;
} PirConstEntry;

typedef struct {
    PirConstEntry *data;
    uint32_t       len;
    uint32_t       cap;
    uint32_t      *htab;     /* open-addressing index table (idx + 1, 0 = empty), built for len > 16 */
    uint32_t       htab_cap;
    uint32_t       htab_len; /* tracks pool->len at last hash insert; detects external len=0 resets */
} PirConstPool;

uint32_t pir_const_pool_add(PirConstPool *pool, uint64_t bits, uint8_t width);
void     pir_const_pool_free(PirConstPool *pool);
/* Emit .section .rodata entries labeled <lp><tag><fn_index>_<i>.
 * If dir64 == NULL, 8-byte entries emit two LE .long directives; else "\t<dir64> 0x...". */
void     pir_asm_emit_const_pool(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                                 const PirConstPool *pool, const char *lbl_tag, const char *dir64);

/* Shared symbol/identifier matching utilities for target asm emitters. */
bool pir_asm_name_in_list(const char *s, const char *const *list, size_t n, bool ci);
bool pir_asm_is_bare_ident(const char *s, bool allow_leading_dot, bool allow_dollar);
bool pir_asm_quote_leading_dot(const char *name);

/* Shared sibling-ISA assembly helpers (ARM32/Thumb, x86/x64, MIPS, RISC-V/LoongArch, PPC, SPARC). */
bool        pir_asm_arm32_needs_sym_quote(const char *name);
const char *pir_asm_arm32_gp_name(uint32_t reg_num);
const char *pir_asm_arm32_cond_str(MCond c);
void        pir_asm_arm32_emit_reg_list(FILE *out, uint32_t mask);

bool        pir_asm_x86_needs_sym_quote(const char *s);
const char *pir_asm_x86_cc_str(MCond c);
const char *pir_asm_x86_ptr_qual(uint8_t width);

bool        pir_asm_mips_needs_sym_quote(const char *s);
void        pir_asm_mips_emit_bcc(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                                  MCond c, const char *rs1, const char *rs2, uint32_t dst_blk,
                                  bool need_branch_relax, uint32_t *local_seq);

bool        pir_asm_rv_needs_sym_quote(const char *s);
const char *pir_asm_rv_bcc_mnem(MCond c, bool *out_swap);

void        pir_asm_ppc_prepare_op_sym(FILE *out, const PirTargetSpec *target,
                                       const char *name, const char *tag,
                                       uint32_t *local_seq, char *alias_buf, size_t alias_sz);
void        pir_asm_ppc_emit_bc(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                                MCond c, uint32_t dst_blk,
                                bool need_branch_relax, uint32_t *local_seq);

void        pir_asm_sparc_emit_mem_op(FILE *out, const char *mnem, const char *reg,
                                      const char *base, int64_t imm, bool is_store);

#endif /* PIR_BACKEND_ASM_COMMON_H */
