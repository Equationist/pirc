/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * PIR Universal Linker (pirld / pirc link)
 * Supports:
 *   - ELF32 & ELF64 (LE/BE, REL/RELA, all 23 native PIR architectures, GNU -T scripts, --oformat=binary)
 *   - Mach-O 64-bit (macOS ARM64 & x86-64 executables, .tbd/.dylib, chained fixups, ad-hoc SHA-256 codesign)
 *   - PE32+ / COFF 64-bit (Windows x86-64 & ARM64 .exe, .lib short imports, IAT/ILT, .reloc, .tls)
 */

#ifndef PIR_LD_H
#define PIR_LD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "obj/obj_fmt.h"

/* =========================================================================
 * Linker Enums & Options
 * ========================================================================= */

typedef enum {
    LD_FMT_AUTO = 0,
    LD_FMT_ELF,
    LD_FMT_MACHO,
    LD_FMT_PE,
} PirLdFmt;

typedef enum {
    LD_OFORMAT_DEFAULT = 0,
    LD_OFORMAT_BINARY, /* Flat raw binary (--oformat=binary) */
} PirLdOFormat;

typedef enum {
    LD_SEC_ALLOC      = 1u << 0u,
    LD_SEC_WRITE      = 1u << 1u,
    LD_SEC_EXEC       = 1u << 2u,
    LD_SEC_NOBITS     = 1u << 3u,
    LD_SEC_TLS        = 1u << 4u,
    LD_SEC_INIT_ARRAY = 1u << 5u,
    LD_SEC_FINI_ARRAY = 1u << 6u,
    LD_SEC_TLV_VARS   = 1u << 7u,
    LD_SEC_CSTRING    = 1u << 8u,
    LD_SEC_COMDAT     = 1u << 9u,
    LD_SEC_DISCARD    = 1u << 10u,
} PirLdSecFlags;

typedef enum {
    LD_BIND_LOCAL = 0,
    LD_BIND_GLOBAL,
    LD_BIND_WEAK,
} PirLdBind;

typedef enum {
    LD_SYM_UNDEF = 0,
    LD_SYM_DEF,
    LD_SYM_ABS,
    LD_SYM_COMMON,
    LD_SYM_SECTION,
    LD_SYM_WEAK_ALIAS,
} PirLdSymKind;

typedef enum {
    LD_G_UNDEF = 0,
    LD_G_DEFINED,
    LD_G_COMMON,
    LD_G_ABS,
    LD_G_LINKER,
    LD_G_DYLIB,
} PirLdGlobalState;

/* =========================================================================
 * Unified Linker Input / Output Data Structures
 * ========================================================================= */

typedef struct {
    uint64_t offset;
    uint32_t sym_idx;
    uint32_t type;        /* Format-specific relocation code */
    int64_t  addend;
    bool     has_addend;  /* True for ELF RELA / Mach-O ADDEND */
    uint8_t  length;      /* Mach-O r_length (0=1B,1=2B,2=4B,3=8B) */
    uint8_t  is_extern;   /* Mach-O r_extern */
} PirLdReloc;

typedef struct {
    char       *name;
    char       *seg_name;    /* Mach-O segment name (e.g. "__TEXT"), or NULL */
    const uint8_t *data;     /* Slice into owning PirLdObj::raw (NULL for NOBITS) */
    uint64_t    size;
    uint64_t    align;
    uint32_t    flags;       /* PirLdSecFlags bitmask */
    uint32_t    fmt_type;    /* ELF sh_type / Mach-O section type */
    uint64_t    fmt_flags;   /* ELF sh_flags / Mach-O section flags / COFF Characteristics */
    uint64_t    src_vmaddr;  /* Original section vmaddr (Mach-O) */
    PirLdReloc *relocs;
    uint32_t    reloc_len;
    uint32_t    reloc_cap;
    /* Placement after layout */
    int32_t     out_sec;     /* Index in ctx->out_secs, or -1 if unplaced/discarded */
    uint64_t    out_off;     /* Byte offset within output section */
    uint64_t    vaddr;       /* Final VMA */
    uint64_t    lma;         /* Final LMA */
} PirLdInSec;

typedef struct {
    char        *name;
    uint32_t     sec_idx;       /* Index into owning PirLdObj::secs, or UINT32_MAX */
    uint64_t     value;         /* Offset in sec, ABS value, or COMMON align */
    uint64_t     size;          /* Symbol size (or COMMON byte size) */
    PirLdBind    bind;
    PirLdSymKind kind;
    bool         is_func;
    bool         is_tls;
    bool         is_thumb;
    bool         is_hidden;
    uint8_t      elf_other;     /* ELF st_other (e.g. PPC64 local entry) */
    uint32_t     alias_sym_idx; /* COFF weak external default alias index */
    uint32_t     global_idx;    /* Index into ctx->globals, or UINT32_MAX */
} PirLdInSym;

typedef struct {
    char       *path;
    uint8_t    *raw;
    size_t      raw_len;
    bool        owns_raw;
    PirLdFmt    fmt;
    PirLdInSec *secs;
    uint32_t    sec_len;
    PirLdInSym *syms;
    uint32_t    sym_len;
    /* COFF short import library descriptor (when is_import_stub == true) */
    bool        is_import_stub;
    char       *imp_dll;
    char       *imp_sym;
    char       *imp_ext_name;
    uint16_t    imp_hint;
    bool        imp_by_ordinal;
    bool        imp_is_data;
} PirLdObj;

typedef struct {
    char             *name;
    PirLdGlobalState  state;
    bool              is_weak;
    bool              is_func;
    bool              is_tls;
    bool              is_thumb;
    bool              is_hidden;
    bool              referenced;
    uint8_t           elf_other;
    uint32_t          obj_idx;       /* Defining object */
    uint32_t          sym_idx;       /* Defining symbol in obj */
    uint32_t          sec_idx;       /* Input section in obj (for LD_G_DEFINED) */
    int32_t           out_sec;       /* Output section (for COMMON / LINKER) */
    uint64_t          out_off;       /* Offset in output section */
    uint64_t          value;         /* Final resolved VMA (or ABS value) */
    uint64_t          common_size;
    uint64_t          common_align;
    /* Dynamic import metadata (Mach-O dylib / PE DLL) */
    uint32_t          dylib_idx;     /* Index into ctx->dylibs, or UINT32_MAX */
    char             *import_name;   /* External import name (if different from name, e.g. __imp_foo) */
    uint16_t          import_hint;
    bool              import_by_ord;
    bool              import_is_data;
    /* Synthesized table slots */
    uint32_t          got_slot;      /* Index in GOT / IAT, or UINT32_MAX */
    uint32_t          stub_slot;     /* Index in PLT / stub table, or UINT32_MAX */
    uint32_t          tlv_slot;      /* Index in Mach-O __thread_ptrs, or UINT32_MAX */
} PirLdGlobal;

typedef struct {
    char     *name;
    char     *seg_name;
    uint8_t  *buf;
    uint64_t  len;
    uint64_t  cap;
    uint64_t  align;
    uint64_t  vaddr;
    uint64_t  lma;
    uint64_t  file_off;
    uint32_t  flags;
    uint32_t  fmt_type;
    uint64_t  fmt_flags;
    uint32_t  phdr_mask;   /* Bitmask of script PHDRS attached to this output section */
    bool      is_noload;
    bool      is_discard;
    bool      has_vaddr;
    bool      has_lma;
} PirLdOutSec;

typedef struct {
    uint64_t offset;
    uint64_t size;
    char    *name;
    bool     extracted;
} PirLdArMember;

typedef struct {
    char    *name;
    uint32_t member_idx;
} PirLdArSym;

typedef struct {
    char          *path;
    uint8_t       *raw;
    size_t         raw_len;
    PirLdArMember *members;
    uint32_t       member_len;
    uint32_t       member_cap;
    PirLdArSym    *syms;
    uint32_t       sym_len;
    uint32_t       sym_cap;
} PirLdArchive;

typedef struct {
    char    *install_name;
    uint32_t current_ver;
    uint32_t compat_ver;
    bool     used;
} PirLdDylib;

typedef struct {
    char    *name;
    uint32_t dylib_idx;
    uint16_t hint;
    bool     by_ordinal;
    bool     is_data;
} PirLdDylibExport;

typedef struct {
    char *dll_name;
    char *sym_name;
} PirLdDllImportSpec;

/* =========================================================================
 * Linker Script AST (GNU ld subset for -T)
 * ========================================================================= */

typedef struct PirLdScript PirLdScript;

/* =========================================================================
 * Top-Level Linker Context
 * ========================================================================= */

typedef struct {
    /* CLI options */
    PirLdFmt     fmt;
    PirLdOFormat oformat;
    char        *output_path;
    char        *script_path;
    char        *entry_name;
    char        *syslibroot;
    char        *emulation;      /* -m elf32ppc / elf64lriscv / etc. */
    char        *arch_name;      /* -arch arm64 / x86_64 */
    uint64_t     base_addr;
    bool         has_base_addr;
    uint16_t     pe_subsystem;   /* Default PE_SUBSYSTEM_WINDOWS_CUI (3) */
    uint32_t     macos_minos;    /* Default 0x000E0000 (14.0.0) */
    uint32_t     macos_sdk;      /* Default 0x000E0000 (14.0.0) */
    bool         allow_undef;
    bool         gc_sections;
    bool         verbose;

    char       **input_paths;
    uint32_t     input_len;
    uint32_t     input_cap;
    char       **lib_dirs;
    uint32_t     lib_dir_len;
    uint32_t     lib_dir_cap;
    char       **libs;           /* -l<name> */
    uint32_t     lib_len;
    uint32_t     lib_cap;
    char       **wrap_syms;      /* --wrap=<sym> */
    uint32_t     wrap_len;
    uint32_t     wrap_cap;
    PirLdDllImportSpec *dll_imports;
    uint32_t     dll_import_len;
    uint32_t     dll_import_cap;

    /* Detected format/target architecture properties */
    bool         is_64;
    bool         is_be;
    uint16_t     elf_machine;
    uint8_t      elf_osabi;
    uint32_t     elf_flags;
    uint32_t     macho_cputype;
    uint32_t     macho_cpusubtype;
    uint16_t     coff_machine;

    /* Loaded objects, archives, dylibs */
    PirLdObj     *objs;
    uint32_t      obj_len;
    uint32_t      obj_cap;

    PirLdArchive *archives;
    uint32_t      archive_len;
    uint32_t      archive_cap;

    PirLdDylib   *dylibs;
    uint32_t      dylib_len;
    uint32_t      dylib_cap;

    PirLdDylibExport *dylib_exports;
    uint32_t          dylib_export_len;
    uint32_t          dylib_export_cap;
    uint32_t         *dylib_ht;
    uint32_t          dylib_ht_cap;

    /* Global symbol table (hash-indexed) */
    PirLdGlobal  *globals;
    uint32_t      global_len;
    uint32_t      global_cap;
    uint32_t     *global_ht;
    uint32_t      global_ht_cap;

    /* Output sections */
    PirLdOutSec  *out_secs;
    uint32_t      out_sec_len;
    uint32_t      out_sec_cap;

    /* Parsed linker script (optional) */
    PirLdScript  *script;

    /* Error tracking */
    bool          had_error;
} PirLdCtx;

/* =========================================================================
 * Core Linker API (ld_core.c)
 * ========================================================================= */

void pir_ld_ctx_init(PirLdCtx *ctx);
void pir_ld_ctx_destroy(PirLdCtx *ctx);
int  pir_ld_main_argv(int argc, char **argv);
bool pir_ld_run(PirLdCtx *ctx);

void pir_ld_error(PirLdCtx *ctx, const char *fmt, ...);
char *pir_ld_strdup(const char *s);
char *pir_ld_strndup(const char *s, size_t n);
bool  pir_ld_glob_match(const char *pat, const char *str);
bool  pir_ld_reloc_in_bounds(PirLdCtx *ctx, const PirLdObj *obj,
                             uint64_t off, uint64_t width, uint64_t sec_size);
bool  pir_ld_check_srange(PirLdCtx *ctx, const PirLdObj *obj,
                          int64_t val, unsigned bits, uint64_t align_mask);
bool  pir_ld_check_urange(PirLdCtx *ctx, const PirLdObj *obj,
                          uint64_t val, unsigned bits, uint64_t align_mask);

/* Global symbol table management */
uint32_t     pir_ld_global_find(const PirLdCtx *ctx, const char *name);
uint32_t     pir_ld_global_get_or_add(PirLdCtx *ctx, const char *name);
uint32_t     pir_ld_find_entry_global(const PirLdCtx *ctx, bool defined_only);
PirLdGlobal *pir_ld_define_linker_sym(PirLdCtx *ctx, const char *name, uint64_t val, bool provide_only);
void         pir_ld_finalize_global_addrs(PirLdCtx *ctx, bool update_insec_vaddr);

/* Dylib / DLL export table management */
uint32_t pir_ld_add_dylib(PirLdCtx *ctx, const char *install_name,
                          uint32_t current_ver, uint32_t compat_ver);
void     pir_ld_add_dylib_export(PirLdCtx *ctx, const char *sym_name, uint32_t dylib_idx,
                                 uint16_t hint, bool by_ordinal, bool is_data);
const PirLdDylibExport *pir_ld_find_dylib_export(const PirLdCtx *ctx, const char *sym_name);

/* Output section helpers */
uint32_t pir_ld_add_out_sec(PirLdCtx *ctx, const char *name, const char *seg_name, uint32_t flags);
int32_t  pir_ld_find_out_sec(const PirLdCtx *ctx, const char *name);
uint64_t pir_ld_osec_append(PirLdOutSec *os, const uint8_t *src, uint64_t n,
                            uint64_t align, bool is_nobits);
void     pir_ld_osec_reserve(PirLdOutSec *os, uint64_t need);

/* Input object / archive loading & symbol resolution */
bool pir_ld_load_object_buf(PirLdCtx *ctx, const char *path,
                            uint8_t *raw, size_t raw_len, bool owns_raw);
bool pir_ld_register_obj_symbols(PirLdCtx *ctx, uint32_t obj_idx);
bool pir_ld_resolve_archives(PirLdCtx *ctx);
bool pir_ld_resolve_dylib_symbols(PirLdCtx *ctx);
void pir_ld_gc_sections(PirLdCtx *ctx);

/* Input section relocation helper */
void pir_ld_insec_add_reloc(PirLdInSec *s, const PirLdReloc *r);

/* Format-specific object parsers & executable writers */
bool pir_ld_elf_parse_obj(PirLdCtx *ctx, PirLdObj *obj);
bool pir_ld_elf_link(PirLdCtx *ctx);
bool pir_ld_elf_apply_reloc(PirLdCtx *ctx, const PirLdObj *obj, const PirLdInSec *ts,
                            const PirLdReloc *r, uint64_t S, uint64_t P, int64_t A,
                            uint64_t G, uint64_t GOT, uint64_t TP, uint64_t GP,
                            uint64_t TOC, uint64_t TLS_BASE, uint64_t TLS_SIZE,
                            uint8_t *loc, uint64_t loc_max);

bool pir_ld_macho_parse_obj(PirLdCtx *ctx, PirLdObj *obj);
bool pir_ld_macho_load_tbd(PirLdCtx *ctx, const char *path, const uint8_t *raw, size_t len);
bool pir_ld_macho_load_dylib(PirLdCtx *ctx, const char *path, const uint8_t *raw, size_t len);
bool pir_ld_macho_link(PirLdCtx *ctx);

bool pir_ld_pe_parse_obj(PirLdCtx *ctx, PirLdObj *obj);
bool pir_ld_pe_link(PirLdCtx *ctx);

/* Linker script engine (ld_script.c) */
PirLdScript *pir_ld_script_parse(PirLdCtx *ctx, const char *path);
void         pir_ld_script_destroy(PirLdScript *sc);
bool         pir_ld_script_layout(PirLdCtx *ctx, PirLdScript *sc);
const char  *pir_ld_script_entry_name(const PirLdScript *sc);
bool         pir_ld_script_sec_is_kept(const PirLdScript *sc, const char *sec_name);
bool         pir_ld_script_has_phdrs(const PirLdScript *sc);
uint32_t     pir_ld_script_phdr_count(const PirLdScript *sc);
bool         pir_ld_script_get_phdr(const PirLdScript *sc, uint32_t idx,
                                    uint32_t *out_type, uint32_t *out_flags);

#endif /* PIR_LD_H */
