/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_OBJ_OBJ_H
#define PIR_OBJ_OBJ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "backend/mir.h"
#include "ir/ir.h"
#include "obj/obj_fmt.h"

struct PirCodeEmitter;

/* =========================================================================
 * Architecture-Independent Relocatable Object Builder (ELF / Mach-O / COFF)
 * ========================================================================= */

typedef enum {
    PIR_SEC_TEXT = 0,
    PIR_SEC_RODATA,
    PIR_SEC_DATA,
    PIR_SEC_BSS,
    PIR_SEC_TDATA,
    PIR_SEC_TBSS,
    PIR_SEC_TLV_VARS,   /* Mach-O __DATA,__thread_vars */
    PIR_SEC_INIT_ARRAY, /* .init_array / __DATA,__mod_init_func / .CRT$XCU */
    PIR_SEC_FINI_ARRAY, /* .fini_array / __DATA,__mod_term_func */
    PIR_SEC_CUSTOM,     /* Custom named section */
} PirObjSecKind;

typedef enum {
    PIR_SYM_LOCAL = 0,
    PIR_SYM_GLOBAL,
    PIR_SYM_WEAK,
    PIR_SYM_HIDDEN,
    PIR_SYM_WEAK_UNDEF,
} PirObjSymBind;

typedef enum {
    PIR_SYM_NOTYPE = 0,
    PIR_SYM_FUNC,
    PIR_SYM_OBJECT,
    PIR_SYM_TLS,
} PirObjSymType;

typedef enum {
    PIR_REL_NONE = 0,
    /* Generic data relocations */
    PIR_REL_ABS64,              /* 64-bit absolute pointer + addend */
    PIR_REL_ABS32,              /* 32-bit absolute pointer + addend */
    PIR_REL_ABS16,              /* 16-bit absolute pointer + addend */
    PIR_REL_ABS16_PM,           /* 16-bit program-memory (word) pointer (AVR) */
    PIR_REL_REL32,              /* 32-bit delta (sym + addend - sub_sym, or PC-relative) */
    PIR_REL_ELF_RAW,            /* Architecture-specific raw ELF r_type in raw_type */
    /* AArch64 relocations */
    PIR_REL_A64_CALL26,         /* BL sym */
    PIR_REL_A64_JUMP26,         /* B sym */
    PIR_REL_A64_ADR_PREL_PG21,  /* ADRP sym (page) */
    PIR_REL_A64_ADD_LO12,       /* ADD sym (pageoff 12) */
    PIR_REL_A64_LDST32_LO12,    /* LDR w, [x, :lo12:sym] */
    PIR_REL_A64_LDST64_LO12,    /* LDR x, [x, :lo12:sym] */
    PIR_REL_A64_GOT_PG21,       /* ADRP sym@GOTPAGE / :got:sym */
    PIR_REL_A64_GOT_LO12,       /* LDR x, [x, sym@GOTPAGEOFF / :got_lo12:sym] */
    PIR_REL_A64_TLVP_PG21,      /* Mach-O ADRP sym@TLVPPAGE */
    PIR_REL_A64_TLVP_LO12,      /* Mach-O LDR x, [x, sym@TLVPPAGEOFF] */
    PIR_REL_A64_TLS_IE_PG21,    /* ELF ADRP :gottprel:sym */
    PIR_REL_A64_TLS_IE_LO12,    /* ELF LDR x, [x, :gottprel_lo12:sym] */
    PIR_REL_A64_TLS_LE_HI12,    /* ELF ADD :tprel_hi12:sym */
    PIR_REL_A64_TLS_LE_LO12,    /* ELF ADD :tprel_lo12_nc:sym */
    PIR_REL_A64_SECREL_HI12,    /* COFF ADD :secrel_hi12:sym */
    PIR_REL_A64_SECREL_LO12,    /* COFF ADD :secrel_lo12:sym */
    /* x86-64 relocations */
    PIR_REL_X64_PC32,           /* RIP-relative 32-bit disp (sym + addend - (P+4)) */
    PIR_REL_X64_PC32_1,         /* RIP-relative 32-bit disp with 1-byte trailing imm (P+5) */
    PIR_REL_X64_PC32_2,         /* RIP-relative 32-bit disp with 2-byte trailing imm (P+6) */
    PIR_REL_X64_PC32_4,         /* RIP-relative 32-bit disp with 4-byte trailing imm (P+8) */
    PIR_REL_X64_PLT32,          /* CALL/JMP 32-bit disp (sym + addend - (P+4)) */
    PIR_REL_X64_GOTPCREL,       /* MOV r64, [rip + sym@GOTPCREL] */
    PIR_REL_X64_TPOFF32,        /* ELF local-exec TLS offset */
    PIR_REL_X64_GOTTPOFF,       /* ELF initial-exec TLS GOT offset */
    PIR_REL_X64_TLV,            /* Mach-O MOV rdi, sym@TLVP(%rip) */
    PIR_REL_X64_SECREL,         /* COFF 32-bit section-relative TLS offset */
} PirObjRelocKind;

typedef struct {
    uint64_t        offset;
    uint32_t        sym_idx;
    uint32_t        sub_sym_idx; /* UINT32_MAX unless PIR_REL_REL32 subtractor */
    PirObjRelocKind kind;
    uint32_t        raw_type;    /* Raw ELF r_type when kind == PIR_REL_ELF_RAW */
    int64_t         addend;
} PirObjReloc;

typedef struct {
    PirObjSecKind kind;
    char         *name;         /* Heap-allocated custom name (or canonical name) */
    uint8_t      *data;
    uint64_t      len;          /* Byte length (for BSS/TBSS, virtual size; data == NULL) */
    uint64_t      cap;
    uint32_t      align;        /* Power-of-two alignment >= 1 */
    bool          is_nobits;    /* True for BSS / TBSS */
    bool          is_exec;
    bool          is_write;
    bool          is_tls;
    PirObjReloc  *relocs;
    uint32_t      reloc_len;
    uint32_t      reloc_cap;
} PirObjSec;

typedef struct {
    char          *name;        /* Unprefixed PIR symbol name (or raw if raw_name=true) */
    uint32_t       sec_idx;     /* UINT32_MAX if undefined */
    uint64_t       offset;
    uint64_t       size;
    PirObjSymBind  bind;
    PirObjSymType  type;
    uint8_t        elf_other;   /* Extra ELF st_other bits (e.g. PPC64 local entry) */
    bool           is_defined;
    bool           raw_name;    /* True => do not prepend '_' on Mach-O (e.g. l_pir_tlv_init_*) */
} PirObjSym;

typedef struct {
    const PirTargetSpec *target;
    uint32_t             elf_flags;   /* Optional ELF e_flags override (0 = use target default) */
    bool                 has_elf_flags;
    PirObjSec           *secs;
    uint32_t             sec_len;
    uint32_t             sec_cap;
    PirObjSym           *syms;
    uint32_t             sym_len;
    uint32_t             sym_cap;
    /* Open-addressed hash table mapping symbol name -> sym_idx + 1 (0 = empty) */
    uint32_t            *sym_ht;
    uint32_t             sym_ht_cap;
} PirObj;

void     pir_obj_init(PirObj *obj, const PirTargetSpec *target);
void     pir_obj_destroy(PirObj *obj);

/* Get or create a section. For custom sections pass PIR_SEC_CUSTOM and custom_name. */
uint32_t pir_obj_get_section(PirObj *obj, PirObjSecKind kind, const char *custom_name);
uint32_t pir_obj_get_custom_section(PirObj *obj, const char *name,
                                    bool is_exec, bool is_write, bool is_nobits, bool is_tls);

/* Emit helpers into section sec_idx */
void     pir_obj_sec_align(PirObj *obj, uint32_t sec_idx, uint32_t align);
void     pir_obj_emit_bytes(PirObj *obj, uint32_t sec_idx, const void *src, uint64_t n);
void     pir_obj_emit_zeros(PirObj *obj, uint32_t sec_idx, uint64_t n);
void     pir_obj_emit_u8(PirObj *obj, uint32_t sec_idx, uint8_t v);
void     pir_obj_emit_u16_le(PirObj *obj, uint32_t sec_idx, uint16_t v);
void     pir_obj_emit_u32_le(PirObj *obj, uint32_t sec_idx, uint32_t v);
void     pir_obj_emit_u64_le(PirObj *obj, uint32_t sec_idx, uint64_t v);
void     pir_obj_emit_u16_be(PirObj *obj, uint32_t sec_idx, uint16_t v);
void     pir_obj_emit_u32_be(PirObj *obj, uint32_t sec_idx, uint32_t v);
void     pir_obj_emit_u64_be(PirObj *obj, uint32_t sec_idx, uint64_t v);
void     pir_obj_emit_u16(PirObj *obj, uint32_t sec_idx, uint16_t v);
void     pir_obj_emit_u32(PirObj *obj, uint32_t sec_idx, uint32_t v);
void     pir_obj_emit_u64(PirObj *obj, uint32_t sec_idx, uint64_t v);
void     pir_obj_patch_u16_le(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint16_t v);
void     pir_obj_patch_u16_be(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint16_t v);
void     pir_obj_patch_u32_le(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint32_t v);
void     pir_obj_patch_u32_be(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint32_t v);

/* Symbol management */
PirObjSymBind pir_obj_bind_from_linkage(PirLinkage linkage);
uint32_t pir_obj_find_or_add_sym(PirObj *obj, const char *name, bool raw_name);
uint32_t pir_obj_define_sym(PirObj *obj, const char *name, bool raw_name,
                            uint32_t sec_idx, uint64_t offset, uint64_t size,
                            PirObjSymBind bind, PirObjSymType type);
void     pir_obj_set_sym_size(PirObj *obj, uint32_t sym_idx, uint64_t size);
void     pir_obj_set_sym_other(PirObj *obj, uint32_t sym_idx, uint8_t elf_other);
void     pir_obj_mark_weak_undef(PirObj *obj, const char *name);

/* Relocations */
void     pir_obj_add_reloc(PirObj *obj, uint32_t sec_idx, uint64_t offset,
                           uint32_t sym_idx, PirObjRelocKind kind, int64_t addend);
void     pir_obj_add_reloc_sub(PirObj *obj, uint32_t sec_idx, uint64_t offset,
                               uint32_t sym_idx, uint32_t sub_sym_idx,
                               PirObjRelocKind kind, int64_t addend);
void     pir_obj_add_elf_reloc(PirObj *obj, uint32_t sec_idx, uint64_t offset,
                               uint32_t sym_idx, uint32_t elf_r_type, int64_t addend);

/* Emit all module globals, TLS variables, weak externs, and symbol aliases */
bool     pir_obj_emit_globals(PirObj *obj, const PirModule *mod, const PirTargetSpec *target);

/* Write final object file (ELF / Mach-O / COFF based on target->os) */
bool     pir_obj_write(const PirObj *obj, const PirTargetSpec *target, const char *output_path);

/* Format-specific writers (called by pir_obj_write) */
bool     pir_obj_write_elf(const PirObj *obj, const PirTargetSpec *target, const char *output_path);
bool     pir_obj_write_macho(const PirObj *obj, const PirTargetSpec *target, const char *output_path);
bool     pir_obj_write_coff(const PirObj *obj, const PirTargetSpec *target, const char *output_path);

/* Internal shared helpers for ELF / Mach-O / COFF writers and asm_common */
bool     pir_obj_sec_in_bounds(const PirObjSec *sec, const uint8_t *sec_data,
                               uint64_t off, uint64_t width);
bool     pir_obj_sec_read_u32(const PirObjSec *sec, const uint8_t *sec_data,
                              uint64_t off, bool be, uint32_t *out);
bool     pir_obj_patch_sec_u16(const PirObjSec *sec, uint8_t *sec_data,
                               uint64_t off, uint16_t v, bool be);
bool     pir_obj_patch_sec_u32(const PirObjSec *sec, uint8_t *sec_data,
                               uint64_t off, uint32_t v, bool be);
bool     pir_obj_patch_sec_u64(const PirObjSec *sec, uint8_t *sec_data,
                               uint64_t off, uint64_t v, bool be);

typedef enum {
    PIR_REL32_ERROR = 0,
    PIR_REL32_RESOLVED,
    PIR_REL32_EMIT_PCREL,
} PirObjRel32Result;

PirObjRel32Result pir_obj_resolve_rel32_sub(const PirObj *obj, uint32_t sec_idx,
                                            uint8_t *sec_data, const PirObjReloc *r,
                                            bool be, bool is_thumb, int64_t *out_addend);

bool      pir_obj_has_sym_name(const PirObj *obj, const char *name);
uint8_t  *pir_obj_sec_mutable(const PirObj *obj, uint8_t **sec_copies, uint32_t si);
void      pir_obj_free_section_clones(uint8_t **clones, uint32_t nsec);

/* Returns true if sec equals pfx or starts with "<pfx>." */
bool     pir_obj_sec_is_prefix(const char *sec, const char *pfx);
/* Returns true if name refers to a function in mod (following PirAlias chains). */
bool     pir_obj_mod_is_func_sym(const PirModule *mod, const char *name);

/* =========================================================================
 * Shared Direct-Object Emitter Base Helpers (for Backend *_encode.c)
 * ========================================================================= */

typedef struct {
    PirObj              *obj;
    const PirModule     *mod;
    const PirTargetSpec *target;
    FILE                *out;
} PirObjBaseCtx;

void pir_obj_std_emitter_setup(struct PirCodeEmitter *em, PirObjBaseCtx *base,
                               PirObj *obj, const PirTargetSpec *target,
                               bool (*emit_func)(struct PirCodeEmitter *, const PirModule *,
                                                 const MFunc *));
bool pir_obj_std_emit_header(struct PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target);
bool pir_obj_std_emit_globals(struct PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target);
bool pir_obj_std_emit_footer(struct PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target);

/* Select/create the text section for fn (honoring fn->section or optional .text.<name>
 * split for --gc-sections) and align it if align > 1. */
uint32_t pir_obj_begin_func_section(PirObj *obj, const PirFunction *fn,
                                    bool split_text_sections, uint32_t align);

/* Snapshot & rollback for .text / .rodata lengths and reloc counts on branch-relax retry. */
typedef struct {
    uint32_t text_sec;
    uint64_t text_len;
    uint32_t text_reloc_len;
    uint32_t ro_sec;        /* UINT32_MAX if .rodata did not yet exist */
    uint64_t ro_len;
    uint32_t ro_reloc_len;
} PirObjSecSnap;

PirObjSecSnap pir_obj_snap_take(const PirObj *obj, uint32_t text_sec);
void          pir_obj_snap_restore(PirObj *obj, const PirObjSecSnap *snap);

/* Growable intra-function branch / jump-table fixup vector. */
typedef struct {
    uint32_t kind;
    uint32_t sec_idx;
    uint64_t pos;
    uint32_t target;
    uint64_t aux;
} PirObjFixup;

typedef struct {
    PirObjFixup *data;
    uint32_t     len;
    uint32_t     cap;
} PirObjFixupVec;

void pir_obj_fixup_push(PirObjFixupVec *v, uint32_t kind, uint32_t sec_idx,
                        uint64_t pos, uint32_t target, uint64_t aux);
void pir_obj_fixup_clear(PirObjFixupVec *v);
void pir_obj_fixup_free(PirObjFixupVec *v);

/* O(1) interned .rodata constant pool (open-addressed hash table once len > 16). */
typedef struct {
    uint64_t bits;
    uint8_t  width;   /* Total byte size (4, 8, 16, 32, 64) */
    uint8_t  elem_w;  /* Element byte size (4 or 8) */
    uint32_t sym_idx; /* Local symbol index in .rodata */
} PirObjConstEntry;

typedef struct {
    PirObjConstEntry *data;
    uint32_t          len;
    uint32_t          cap;
    uint32_t         *htab;     /* Open-addressed index table (idx + 1, 0 = empty) */
    uint32_t          htab_cap;
    uint32_t          htab_len;
    uint32_t          seq;      /* Monotonic label suffix counter across resets */
} PirObjConstPool;

uint32_t pir_obj_const_pool_intern(PirObjConstPool *pool, PirObj *obj,
                                   uint64_t bits, uint8_t width, uint8_t elem_w);
void     pir_obj_const_pool_clear(PirObjConstPool *pool);
void     pir_obj_const_pool_free(PirObjConstPool *pool);

#endif /* PIR_OBJ_OBJ_H */
