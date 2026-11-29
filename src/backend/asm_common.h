/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
const char  *pir_asm_sym_pfx(const PirTargetSpec *target);
const char  *pir_asm_lbl_pfx(const PirTargetSpec *target);
uint32_t     pir_asm_log2_align(uint32_t align);
MCond        pir_asm_invert_cond(MCond c);

/* Emit a properly escaped double-quoted C/gas string literal (including quotes). */
void pir_asm_emit_escaped_cstr(FILE *out, const char *s);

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

/* Emit DWARF .file directives, map PirFileId to 1-based DWARF index, and emit deduped .loc. */
void     pir_asm_emit_dwarf_files(FILE *out, const PirModule *mod);
uint32_t pir_asm_dwarf_file_num(const PirModule *mod, PirFileId fid);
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

/* Emit PC-relative switch jump tables following a function body. */
void pir_asm_emit_jtables(FILE *out, const PirTargetSpec *target, const MFunc *mf,
                          const uint32_t *blk_redir);

/* Emit all non-extern module globals (data, rodata, bss, TLS). */
bool pir_asm_emit_globals(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                          PirAsmNeedsQuoteFn arch_needs_quote);

/* Emit Mach-O DWARF CU footer + .subsections_via_symbols, or ELF .note.GNU-stack. */
bool pir_asm_emit_module_footer(FILE *out, const PirModule *mod, const PirTargetSpec *target);

/* Fail-fast diagnostic when a target asm emitter sees an unsupported MIR opcode. */
void pir_asm_unexpected_op(const char *arch_name, MOpcode op);

/* Standard emitter base context (embed as first field of arch-specific ctx or use directly). */
typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
    PirAsmNeedsQuoteFn   needs_quote;
    const char          *header_prefix;
    const char          *header_suffix;
    bool                 header_emit_text_sec;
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

/* Reusable deduplicating literal pool for FP/integer constants. */
typedef struct {
    uint64_t bits;
    uint8_t  width;
} PirConstEntry;

typedef struct {
    PirConstEntry *data;
    uint32_t       len;
    uint32_t       cap;
} PirConstPool;

uint32_t pir_const_pool_add(PirConstPool *pool, uint64_t bits, uint8_t width);
void     pir_const_pool_free(PirConstPool *pool);
/* Emit .section .rodata entries labeled <lp><tag><fn_index>_<i>.
 * If dir64 == NULL, 8-byte entries emit two LE .long directives; else "\t<dir64> 0x...". */
void     pir_asm_emit_const_pool(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                                 const PirConstPool *pool, const char *lbl_tag, const char *dir64);

#endif /* PIR_BACKEND_ASM_COMMON_H */
