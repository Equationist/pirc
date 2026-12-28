/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/asm_common.h"
#include "backend/backend.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "lower/lower.h"
#include "opt/opt.h"
#include "target/target.h"

PirObjFormat pir_asm_obj_format(const PirTargetSpec *target) {
    if (target->os == PIR_OS_MACOS)   return PIR_OBJ_MACHO;
    if (pir_os_is_coff(target->os))   return PIR_OBJ_COFF;
    return PIR_OBJ_ELF;
}

bool pir_asm_is_macho(const PirTargetSpec *target) {
    return pir_asm_obj_format(target) == PIR_OBJ_MACHO;
}

static const char *pir_asm_sym_pfx(const PirTargetSpec *target) {
    return pir_asm_is_macho(target) ? "_" : "";
}

const char *pir_asm_lbl_pfx(const PirTargetSpec *target) {
    return pir_asm_is_macho(target) ? "L" : ".L__pir_";
}

const char *pir_asm_elf_type_pfx(const PirTargetSpec *target) {
    bool is_arm = (target && (target->arch == PIR_ARCH_THUMB2 ||
                              target->arch == PIR_ARCH_THUMB1 ||
                              target->arch == PIR_ARCH_ARM32));
    return is_arm ? "%" : "@";
}

uint32_t pir_asm_log2_align(uint32_t align) {
    uint32_t p = 0u;
    while (align > 1u) {
        align >>= 1u;
        p++;
    }
    return p;
}

MCond pir_asm_invert_cond(MCond c) {
    switch (c) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_CS: return MCOND_CC;
        case MCOND_CC: return MCOND_CS;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_HI: return MCOND_LS;
        case MCOND_LS: return MCOND_HI;
        case MCOND_GE: return MCOND_LT;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GT: return MCOND_LE;
        case MCOND_LE: return MCOND_GT;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return MCOND_NE;
}

static void pir_asm_emit_escaped_cstr(FILE *out, const char *s) {
    fputc('"', out);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                fputc('\\', out);
                fputc((int)c, out);
            } else if (c == '\n') {
                fputs("\\n", out);
            } else if (c == '\r') {
                fputs("\\r", out);
            } else if (c == '\t') {
                fputs("\\t", out);
            } else if (c < 0x20u || c >= 0x7fu) {
                fprintf(out, "\\%03o", (unsigned)c);
            } else {
                fputc((int)c, out);
            }
        }
    }
    fputc('"', out);
}

static bool is_bare_asm_sym_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '.';
}

void pir_asm_emit_sym(FILE *out, const PirTargetSpec *target,
                      const char *name, const char *suffix,
                      PirAsmNeedsQuoteFn arch_needs_quote) {
    if (name && strncmp(name, "__pir_lsda_", 11) == 0) {
        fprintf(out, "%sUW_%s%s", pir_asm_lbl_pfx(target), name + 11, suffix ? suffix : "");
        return;
    }
    const char *sp = pir_asm_sym_pfx(target);
    if (!name) name = "";
    if (pir_sym_is_raw(name)) {
        name++;
        sp = "";
    }
    bool has_suffix = (suffix && suffix[0] != '\0');
    bool bare = (name[0] != '\0');
    for (const char *p = name; *p && bare; ++p) {
        if (!is_bare_asm_sym_char((unsigned char)*p)) bare = false;
    }
    if (bare && sp[0] == '\0') {
        /* Without a leading '_', identifiers starting with a digit or '$', or equal to ".",
         * or colliding with target register/keyword names must be quoted for gas/LLVM-as. */
        unsigned char c0 = (unsigned char)name[0];
        if ((c0 >= '0' && c0 <= '9') || c0 == '$' ||
            strcmp(name, ".") == 0 ||
            (arch_needs_quote && arch_needs_quote(name))) {
            bare = false;
        }
    }
    if (bare) {
        fputs(sp, out);
        fputs(name, out);
        if (has_suffix) fputs(suffix, out);
        return;
    }
    fputc('"', out);
    fputs(sp, out);
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            fputc('\\', out);
            fputc((int)c, out);
        } else if (c < 0x20u || c == 0x7fu) {
            fprintf(out, "\\%03o", (unsigned)c);
        } else {
            /* Emit printable ASCII and raw UTF-8 bytes (>= 0x80) verbatim so LLVM-MC/GAS
             * preserves the exact byte sequence in Mach-O/ELF symbol tables. */
            fputc((int)c, out);
        }
    }
    fputc('"', out);
    if (has_suffix) fputs(suffix, out);
}

static bool elf_sec_needs_quote(const char *s) {
    if (!s || !s[0]) return true;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$' || c == '-';
        if (!ok) return true;
    }
    return false;
}

static void emit_elf_section_name(FILE *out, const char *sec) {
    if (elf_sec_needs_quote(sec)) {
        /* GNU as / LLVM-MC read characters inside ELF .section "..." names verbatim
         * (no C backslash unescaping except \"), so emit bytes directly without doubling '\'. */
        fputc('"', out);
        if (sec) {
            for (const unsigned char *p = (const unsigned char *)sec; *p; ++p) {
                unsigned char c = *p;
                if (c == '"') {
                    fputs("\\\"", out);
                } else {
                    fputc((int)c, out);
                }
            }
        }
        fputc('"', out);
    } else {
        fputs(sec, out);
    }
}

static bool global_has_reloc(const PirGlobal *g);

void pir_asm_emit_linkage(FILE *out, const PirTargetSpec *target,
                          PirLinkage linkage, const char *name,
                          PirAsmNeedsQuoteFn arch_needs_quote) {
    switch (linkage) {
        case PIR_LINK_EXPORT:
            fputs("\t.globl ", out);
            pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
            fputc('\n', out);
            break;
        case PIR_LINK_HIDDEN:
            fputs("\t.globl ", out);
            pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
            fputc('\n', out);
            if (pir_asm_obj_format(target) == PIR_OBJ_MACHO) {
                fputs("\t.private_extern ", out);
                pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
                fputc('\n', out);
            } else if (pir_asm_obj_format(target) == PIR_OBJ_ELF) {
                fputs("\t.hidden ", out);
                pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
                fputc('\n', out);
            }
            break;
        case PIR_LINK_WEAK:
            if (pir_asm_obj_format(target) == PIR_OBJ_MACHO) {
                fputs("\t.globl ", out);
                pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
                fputc('\n', out);
                fputs("\t.weak_definition ", out);
                pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
                fputc('\n', out);
            } else {
                fputs("\t.weak ", out);
                pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
                fputc('\n', out);
            }
            break;
        case PIR_LINK_INTERNAL:
        case PIR_LINK_EXTERN:
            break;
    }
}

/* Per-module cache of merged custom ELF section flags (exec/write/tls/nonzero)
 * so repeated functions/globals in the same custom section avoid O(N^2) scans. */
enum {
    ELF_SEC_EXEC    = 1u << 0,
    ELF_SEC_WRITE   = 1u << 1,
    ELF_SEC_TLS     = 1u << 2,
    ELF_SEC_NONZERO = 1u << 3
};

#define ELF_SEC_CACHE_CAP 32u

typedef struct {
    const PirModule   *mod;
    const PirFunction *funcs_ptr;
    uint32_t           funcs_len;
    const PirGlobal   *globals_ptr;
    uint32_t           globals_len;
    uint32_t           count;
    const char        *names[ELF_SEC_CACHE_CAP];
    uint8_t            masks[ELF_SEC_CACHE_CAP];
} ElfSecFlagsCache;

static ElfSecFlagsCache g_elf_sec_cache;

static void elf_sec_cache_reset(void) {
    g_elf_sec_cache.mod   = NULL;
    g_elf_sec_cache.count = 0u;
}

static uint8_t elf_sec_lookup_mod_flags(const PirModule *mod, const char *custom_sec) {
    if (!mod) return 0u;
    if (g_elf_sec_cache.mod != mod ||
        g_elf_sec_cache.funcs_ptr != mod->funcs.data ||
        g_elf_sec_cache.funcs_len != mod->funcs.len ||
        g_elf_sec_cache.globals_ptr != mod->globals.data ||
        g_elf_sec_cache.globals_len != mod->globals.len) {
        g_elf_sec_cache.mod         = mod;
        g_elf_sec_cache.funcs_ptr   = mod->funcs.data;
        g_elf_sec_cache.funcs_len   = mod->funcs.len;
        g_elf_sec_cache.globals_ptr = mod->globals.data;
        g_elf_sec_cache.globals_len = mod->globals.len;
        g_elf_sec_cache.count       = 0u;
    }
    for (uint32_t i = 0u; i < g_elf_sec_cache.count; ++i) {
        if (strcmp(g_elf_sec_cache.names[i], custom_sec) == 0) {
            return g_elf_sec_cache.masks[i];
        }
    }
    uint8_t mask = 0u;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (f->is_defined && f->section && strcmp(f->section, custom_sec) == 0) {
            mask |= ELF_SEC_EXEC | ELF_SEC_NONZERO;
        }
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *og = &mod->globals.data[gi];
        if (og->linkage == PIR_LINK_EXTERN || !og->section ||
            strcmp(og->section, custom_sec) != 0) {
            continue;
        }
        if (!pir_global_is_all_zero(og)) mask |= ELF_SEC_NONZERO;
        if (og->seg == PIR_GSEG_TLS) mask |= ELF_SEC_TLS | ELF_SEC_WRITE;
        else if (og->seg != PIR_GSEG_RODATA || global_has_reloc(og)) mask |= ELF_SEC_WRITE;
    }
    if (g_elf_sec_cache.count < ELF_SEC_CACHE_CAP) {
        g_elf_sec_cache.names[g_elf_sec_cache.count] = custom_sec;
        g_elf_sec_cache.masks[g_elf_sec_cache.count] = mask;
        g_elf_sec_cache.count++;
    }
    return mask;
}

static void emit_elf_section_directive(FILE *out, const PirModule *mod,
                                       const PirTargetSpec *target,
                                       const char *custom_sec, PirGlobalSeg seg,
                                       bool has_reloc, bool is_zero, bool is_func) {
    const char *tp = pir_asm_elf_type_pfx(target);
    bool no_elf_tls = !pir_target_has_native_tls(target);
    if (!custom_sec || custom_sec[0] == '\0') {
        if (is_func) {
            fputs("\t.text\n", out);
            return;
        }
        switch (seg) {
            case PIR_GSEG_RODATA:
                if (has_reloc) fprintf(out, "\t.section .data.rel.ro,\"aw\",%sprogbits\n", tp);
                else           fputs("\t.section .rodata\n", out);
                break;
            case PIR_GSEG_DATA:
                fputs(is_zero ? "\t.bss\n" : "\t.data\n", out);
                break;
            case PIR_GSEG_TLS:
                if (no_elf_tls) {
                    fputs(is_zero ? "\t.bss\n" : "\t.data\n", out);
                } else {
                    fprintf(out, is_zero ? "\t.section .tbss,\"awT\",%snobits\n"
                                         : "\t.section .tdata,\"awT\",%sprogbits\n", tp);
                }
                break;
        }
        return;
    }

    if (strchr(custom_sec, ',') == NULL) {
        const char *builtin_dir = pir_target_elf_builtin_section_dir(custom_sec);
        if (builtin_dir) {
            fputs(builtin_dir, out);
            return;
        }

        static const struct { const char *pfx; const char *type; } ARRAY_SECS[] = {
            { ".init_array",    "init_array" },
            { ".fini_array",    "fini_array" },
            { ".preinit_array", "preinit_array" },
        };
        for (size_t i = 0u; i < sizeof(ARRAY_SECS) / sizeof(ARRAY_SECS[0]); ++i) {
            if (pir_obj_sec_is_prefix(custom_sec, ARRAY_SECS[i].pfx)) {
                fputs("\t.section ", out);
                emit_elf_section_name(out, custom_sec);
                fprintf(out, ",\"aw\",%s%s\n", tp, ARRAY_SECS[i].type);
                return;
            }
        }
    }

    /* Merge ELF flags/type across ALL funcs and globals sharing this custom section. */
    uint8_t mm = elf_sec_lookup_mod_flags(mod, custom_sec);
    bool eff_exec  = is_func || ((mm & ELF_SEC_EXEC) != 0u);
    bool eff_write = (!is_func && (seg != PIR_GSEG_RODATA || has_reloc)) || ((mm & ELF_SEC_WRITE) != 0u);
    bool eff_tls   = (!is_func && seg == PIR_GSEG_TLS) || ((mm & ELF_SEC_TLS) != 0u);
    bool eff_zero  = (!is_func && is_zero) && ((mm & ELF_SEC_NONZERO) == 0u);
    char flags[8];
    size_t fl = 0u;
    flags[fl++] = 'a';
    if (eff_write) flags[fl++] = 'w';
    if (eff_exec)  flags[fl++] = 'x';
    if (eff_tls && !no_elf_tls) flags[fl++] = 'T';
    flags[fl] = '\0';
    fputs("\t.section ", out);
    emit_elf_section_name(out, custom_sec);
    fprintf(out, ",\"%s\",%s%s\n", flags, tp, eff_zero ? "nobits" : "progbits");
}

bool pir_asm_map_elf_to_macho_sec(const char *name, bool is_exec, bool is_write, bool is_nobits,
                                  const char **out_seg, const char **out_sec, const char **out_type) {
    if (!name || name[0] == '\0') return false;
    if (pir_obj_sec_is_prefix(name, ".init_array") ||
        pir_obj_sec_is_prefix(name, ".preinit_array")) {
        *out_seg  = "__DATA";
        *out_sec  = "__mod_init_func";
        *out_type = "mod_init_funcs";
        return true;
    }
    if (pir_obj_sec_is_prefix(name, ".fini_array")) {
        *out_seg  = "__DATA";
        *out_sec  = "__mod_term_func";
        *out_type = "mod_term_funcs";
        return true;
    }
    if (pir_obj_sec_is_prefix(name, ".data.rel.ro")) {
        *out_seg  = "__DATA_CONST";
        *out_sec  = "__const";
        *out_type = NULL;
        return true;
    }
    if (pir_obj_sec_is_prefix(name, ".rodata")) {
        *out_seg  = is_write ? "__DATA_CONST" : "__TEXT";
        *out_sec  = "__const";
        *out_type = NULL;
        return true;
    }
    if (is_exec || pir_obj_sec_is_prefix(name, ".text")) {
        *out_seg  = "__TEXT";
        *out_sec  = "__text";
        *out_type = "regular,pure_instructions";
        return true;
    }
    if (pir_obj_sec_is_prefix(name, ".bss") && is_nobits) {
        *out_seg  = "__DATA";
        *out_sec  = "__bss";
        *out_type = "zerofill";
        return true;
    }
    if (pir_obj_sec_is_prefix(name, ".data")) {
        *out_seg  = "__DATA";
        *out_sec  = "__data";
        *out_type = NULL;
        return true;
    }
    return false;
}

static void emit_macho_section_directive(FILE *out, const char *custom_sec, PirGlobalSeg seg,
                                         bool has_reloc, bool is_zero, bool is_func) {
    if (custom_sec && custom_sec[0] != '\0') {
        const char *c1 = strchr(custom_sec, ',');
        if (c1 != NULL && strchr(custom_sec, ';') == NULL) {
            if (is_func && strchr(c1 + 1, ',') == NULL) {
                fprintf(out, "\t.section %s,regular,pure_instructions\n", custom_sec);
            } else {
                fprintf(out, "\t.section %s\n", custom_sec);
            }
            return;
        }
        if (is_func) {
            fputs("\t.section __TEXT,__text,regular,pure_instructions\n", out);
            return;
        }
        /* Map ELF-style custom section names to valid Mach-O SEGMENT,section syntax. */
        const char *mseg = NULL, *msec = NULL, *mtype = NULL;
        bool is_write = (seg != PIR_GSEG_RODATA) || has_reloc;
        if (pir_asm_map_elf_to_macho_sec(custom_sec, false, is_write, is_zero, &mseg, &msec, &mtype)) {
            if (mtype != NULL && strcmp(mtype, "zerofill") != 0) {
                fprintf(out, "\t.section %s,%s,%s\n", mseg, msec, mtype);
            } else {
                fprintf(out, "\t.section %s,%s\n", mseg, msec);
            }
        } else {
            fputs("\t.section __DATA,__data\n", out);
        }
        return;
    }
    if (is_func) {
        fputs("\t.section __TEXT,__text,regular,pure_instructions\n", out);
        return;
    }
    switch (seg) {
        case PIR_GSEG_RODATA:
            fprintf(out, "\t.section %s\n", has_reloc ? "__DATA_CONST,__const" : "__TEXT,__const");
            break;
        case PIR_GSEG_DATA:
            fputs("\t.section __DATA,__data\n", out);
            break;
        case PIR_GSEG_TLS:
            fputs("\t.section __DATA,__thread_data,thread_local_regular\n", out);
            break;
    }
}

static void emit_coff_section_directive(FILE *out, const PirTargetSpec *target,
                                        const char *custom_sec, PirGlobalSeg seg,
                                        bool has_reloc, bool is_zero, bool is_func) {
    if (custom_sec && custom_sec[0] != '\0') {
        if (strcmp(custom_sec, ".text") == 0) {
            fputs("\t.text\n", out);
            return;
        }
        if (strcmp(custom_sec, ".data") == 0) {
            fputs("\t.data\n", out);
            return;
        }
        if (strcmp(custom_sec, ".bss") == 0 && is_zero) {
            fputs("\t.bss\n", out);
            return;
        }
        if (strncmp(custom_sec, ".rodata", 7u) == 0 || strcmp(custom_sec, ".rdata") == 0) {
            fputs("\t.section .rdata,\"dr\"\n", out);
            return;
        }
        const char *flags = is_func ? "xr"
                          : (seg == PIR_GSEG_RODATA && !has_reloc) ? "dr"
                          : "dw";
        fputs("\t.section ", out);
        emit_elf_section_name(out, custom_sec);
        fprintf(out, ",\"%s\"\n", flags);
        return;
    }
    if (is_func) {
        fputs("\t.text\n", out);
        return;
    }
    switch (seg) {
        case PIR_GSEG_RODATA:
            fputs("\t.section .rdata,\"dr\"\n", out);
            break;
        case PIR_GSEG_DATA:
            fputs(is_zero ? "\t.bss\n" : "\t.data\n", out);
            break;
        case PIR_GSEG_TLS:
            if (!pir_target_has_native_tls(target)) {
                fputs(is_zero ? "\t.bss\n" : "\t.data\n", out);
            } else {
                fputs("\t.section .tls$,\"dw\"\n", out);
            }
            break;
    }
}

void pir_asm_emit_section_directive(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                    const char *custom_sec, PirGlobalSeg seg,
                                    bool has_reloc, bool is_zero, bool is_func) {
    switch (pir_asm_obj_format(target)) {
        case PIR_OBJ_MACHO:
            emit_macho_section_directive(out, custom_sec, seg, has_reloc, is_zero, is_func);
            break;
        case PIR_OBJ_COFF:
            emit_coff_section_directive(out, target, custom_sec, seg, has_reloc, is_zero, is_func);
            break;
        case PIR_OBJ_ELF:
            emit_elf_section_directive(out, mod, target, custom_sec, seg, has_reloc, is_zero, is_func);
            break;
    }
}

void pir_asm_emit_dwarf_files(FILE *out, const PirModule *mod) {
    for (uint32_t i = 0u; i < mod->files.len; ++i) {
        fprintf(out, "\t.file %u ", i + 1u);
        pir_asm_emit_escaped_cstr(out, mod->files.data[i].path);
        fputc('\n', out);
    }
}

static uint32_t pir_asm_dwarf_file_num(const PirModule *mod, PirFileId fid) {
    if (fid < mod->files.len && mod->files.data[fid].id == fid) return fid + 1u;
    if (fid > 0u && fid <= mod->files.len && mod->files.data[fid - 1u].id == fid) return fid;
    for (uint32_t i = 0u; i < mod->files.len; ++i) {
        if (mod->files.data[i].id == fid) {
            return i + 1u;
        }
    }
    return 1u;
}

void pir_asm_emit_dwarf_loc(FILE *out, const PirModule *mod, const PirFunction *fn,
                            PirDwarfLocState *st, uint32_t loc_idx) {
    if (loc_idx != 0u && loc_idx != st->last_loc && loc_idx < fn->locs.len) {
        const PirSourceLoc *sl = &fn->locs.data[loc_idx];
        bool is_prolog_end = (st->last_loc == 0u && fn->dbg_id != PIR_INVALID_ID);
        fprintf(out, "\t.loc %u %u %u%s\n",
                pir_asm_dwarf_file_num(mod, sl->file_id), sl->line, sl->col,
                is_prolog_end ? " prologue_end" : "");
        st->last_loc    = loc_idx;
        st->emitted_any = true;
    } else if (!st->emitted_any && mod->files.len > 0u) {
        fputs("\t.loc 1 0 0\n", out);
        st->emitted_any = true;
    }
}

void pir_asm_emit_func_prologue(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                const MFunc *mf, uint32_t p2align, const char *elf_type_pfx,
                                PirAsmNeedsQuoteFn arch_needs_quote) {
    const PirFunction *fn = mf->pir_fn;
    const char *lp = pir_asm_lbl_pfx(target);
    PirObjFormat fmt = pir_asm_obj_format(target);

    pir_asm_emit_section_directive(out, mod, target, fn->section, PIR_GSEG_RODATA, false, false, true);
    if (fmt == PIR_OBJ_COFF) {
        int scl = (fn->linkage == PIR_LINK_INTERNAL) ? 3 : 2;
        fputs("\t.def ", out);
        pir_asm_emit_sym(out, target, fn->name, NULL, arch_needs_quote);
        fprintf(out, "; .scl %d; .type 32; .endef\n", scl);
    }
    pir_asm_emit_linkage(out, target, fn->linkage, fn->name, arch_needs_quote);
    if (fmt == PIR_OBJ_ELF) {
        fputs("\t.type ", out);
        pir_asm_emit_sym(out, target, fn->name, NULL, arch_needs_quote);
        fprintf(out, ", %sfunction\n", elf_type_pfx);
    }
    fprintf(out, "\t.p2align %u\n", p2align);
    if (target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_THUMB1) {
        fputs("\t.thumb_func\n", out);
    }
    pir_asm_emit_sym(out, target, fn->name, NULL, arch_needs_quote);
    fputs(":\n", out);
    if ((mod->files.len > 0u && fmt == PIR_OBJ_MACHO) || mod->dbg_recs.len > 0u) {
        fprintf(out, "%sfunc_begin%u:\n", lp, mf->fn_index);
    }
    if (fmt != PIR_OBJ_COFF) {
        fputs("\t.cfi_startproc\n", out);
    }
}

void pir_asm_emit_func_epilogue(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                const MFunc *mf, PirAsmNeedsQuoteFn arch_needs_quote) {
    const PirFunction *fn = mf->pir_fn;
    const char *lp = pir_asm_lbl_pfx(target);
    PirObjFormat fmt = pir_asm_obj_format(target);

    if ((mod->files.len > 0u && fmt == PIR_OBJ_MACHO) || mod->dbg_recs.len > 0u) {
        fprintf(out, "%sfunc_end%u:\n", lp, mf->fn_index);
    }
    if (fmt != PIR_OBJ_COFF) {
        fputs("\t.cfi_endproc\n", out);
    }
    if (fmt == PIR_OBJ_ELF) {
        fputs("\t.size ", out);
        pir_asm_emit_sym(out, target, fn->name, NULL, arch_needs_quote);
        fputs(", .-", out);
        pir_asm_emit_sym(out, target, fn->name, NULL, arch_needs_quote);
        fputc('\n', out);
    }
    fputc('\n', out);
}

void pir_asm_build_blk_redir(const MFunc *mf, MOpcode jmp_op,
                             uint32_t **out_redir, bool **out_skip) {
    uint32_t nblks = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = nblks ? (bool *)calloc((size_t)nblks, sizeof(bool)) : NULL;
    if (nblks && !blk_skip) abort();

    if (jmp_op == MI_NOP) {
        blk_redir = nblks ? (uint32_t *)malloc((size_t)nblks * sizeof(uint32_t)) : NULL;
        if (nblks && !blk_redir) abort();
        for (uint32_t b = 0u; b < nblks; ++b) blk_redir[b] = b;
        *out_redir = blk_redir;
        *out_skip  = blk_skip;
        return;
    }

    mfunc_build_blk_redir(mf, jmp_op, false, &blk_redir);
    for (uint32_t b = 1u; b < nblks; ++b) {
        if (blk_redir[b] != b) blk_skip[b] = true;
    }
    /* Guard: never skip a trampoline block b if the immediately preceding live block
     * can fall through into b (e.g. after post-RA fallthrough jump elision). */
    for (uint32_t b = 1u; b < nblks; ++b) {
        if (!blk_skip[b]) continue;
        /* Find nearest preceding non-skipped block. */
        int64_t pb = (int64_t)b - 1;
        while (pb >= 0 && blk_skip[pb]) pb--;
        if (pb < 0) continue;
        const MBlock *prev = &mf->blocks.data[pb];
        MOpcode last_op = MI_NOP;
        for (uint32_t j = prev->insts.len; j > 0u; --j) {
            if (prev->insts.data[j - 1u].op != MI_NOP) {
                last_op = prev->insts.data[j - 1u].op;
                break;
            }
        }
        bool ends_uncond = (last_op == jmp_op || mopcode_is_uncond_term(last_op));
        if (!ends_uncond) {
            blk_skip[b] = false;
        }
    }
    *out_redir = blk_redir;
    *out_skip  = blk_skip;
}

void pir_asm_build_next_live(const MFunc *mf, const uint32_t *blk_redir,
                             uint32_t **out_next_live) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) {
        *out_next_live = NULL;
        return;
    }
    uint32_t *nl = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!nl) abort();
    uint32_t cur = nb;
    for (uint32_t b = nb; b-- > 0u; ) {
        nl[b] = cur;
        if (!blk_redir || blk_redir[b] == b) cur = b;
    }
    *out_next_live = nl;
}

/* ---- Principled Natural-Loop Alignment Gate & Dispatcher Budget ---- */

enum {
    LOOP_BLK_CALL   = 1u << 0,
    LOOP_BLK_SWITCH = 1u << 1,
    LOOP_BLK_VEC    = 1u << 2,
    LOOP_BLK_FALL   = 1u << 3,
    LOOP_BLK_JT_TGT = 1u << 4
};

#define LOOP_ALIGN_MAX_FN_EST_INSTS 16384u
#define LOOP_ALIGN_MAX_HEADERS      16u
#define LOOP_ALIGN_MAX_VEC32_INSTS  32u

static bool loop_align_is_vec_op(const MInst *ins) {
    MOpcode op = ins->op;
    if (op >= MI_X64_PADDB && op <= MI_X64_PSRAD_I) {
        if (op == MI_X64_VFMADD213 || op == MI_X64_VFMADD213_RM ||
            op == MI_X64_VFMADD213_RM_IDX) {
            return !(ins->width == 4u || (ins->width == 8u && ins->aux_width == 8u));
        }
        return true;
    }
    if (op >= MI_X64_MOVX_RR && op <= MI_X64_XORPS && ins->width >= 16u) return true;
    if (op >= MI_VEC_LD && op <= MI_VEC_ABI_COPY) return true;
    return false;
}

typedef struct {
    uint32_t *succ_off;
    uint32_t *succ_adj;
    uint32_t *pred_off;
    uint32_t *pred_adj;
    uint32_t *edge_mark;
    uint32_t  total_edges;
    bool      fill;
} LoopCfgBuild;

static void loop_cfg_add_edge(LoopCfgBuild *g, uint32_t b, uint32_t dst, uint32_t nb) {
    if (dst >= nb || g->edge_mark[dst] == b + 1u) return;
    g->edge_mark[dst] = b + 1u;
    if (!g->fill) {
        g->succ_off[b + 1u]++;
        g->pred_off[dst + 1u]++;
        g->total_edges++;
    } else {
        g->succ_adj[g->succ_off[b]++] = dst;
        g->pred_adj[g->pred_off[dst]++] = b;
    }
}

static void loop_cfg_scan_edges(LoopCfgBuild *g, const MFunc *mf, const uint32_t *blk_redir,
                                const bool *blk_skip, const uint8_t *blk_flags,
                                const uint32_t *next_unskip) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t raw = ins->ops[k].u.block_id;
                    if (raw < nb) {
                        uint32_t dst = blk_redir ? blk_redir[raw] : raw;
                        loop_cfg_add_edge(g, b, dst, nb);
                    }
                } else if (ins->ops[k].kind == MOP_JTABLE) {
                    uint32_t jtid = ins->ops[k].u.jtable_id;
                    if (jtid < mf->jtables.len) {
                        const MJTable *jt = &mf->jtables.data[jtid];
                        if (!jt->skip_bounds_check && jt->default_blk < nb) {
                            uint32_t def = blk_redir ? blk_redir[jt->default_blk] : jt->default_blk;
                            loop_cfg_add_edge(g, b, def, nb);
                        }
                        for (uint32_t ti = 0u; ti < jt->num_entries; ++ti) {
                            uint32_t raw = jt->targets[ti];
                            if (raw < nb) {
                                uint32_t dst = blk_redir ? blk_redir[raw] : raw;
                                loop_cfg_add_edge(g, b, dst, nb);
                            }
                        }
                    }
                }
            }
        }
        if ((blk_flags[b] & LOOP_BLK_FALL) != 0u && next_unskip[b] < nb) {
            loop_cfg_add_edge(g, b, next_unskip[b], nb);
        }
    }
}

static bool loop_cfg_dominates(uint32_t h, uint32_t b,
                               const uint32_t *idom, const uint32_t *rpo_num) {
    uint32_t rh = rpo_num[h];
    uint32_t cur = b;
    while (cur != h && rpo_num[cur] > rh) {
        uint32_t p = idom[cur];
        if (p == cur || p == UINT32_MAX) return false;
        cur = p;
    }
    return cur == h;
}

uint8_t *pir_asm_find_align_loops(const MFunc *mf, const uint32_t *blk_redir,
                                  const bool *blk_skip, uint32_t max_loop_insts,
                                  bool allow_vec32) {
    if (!mf) return NULL;
    uint32_t nb = mf->blocks.len;
    uint8_t *align_log2 = (uint8_t *)calloc((size_t)nb + 1u, sizeof(uint8_t));
    if (!align_log2) abort();
    if (nb <= 1u || max_loop_insts == 0u || (blk_skip && blk_skip[0])) return align_log2;

    uint32_t *blk_insts = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint8_t  *blk_flags = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!blk_insts || !blk_flags) abort();

    uint64_t fn_est_insts = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t ic = 0u;
        uint8_t flags = 0u;
        MOpcode last_op = MI_NOP;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            MOpcode op = ins->op;
            if (op == MI_NOP) continue;
            ic++;
            last_op = op;
            if (ins->is_call || op == MI_A64_BL || op == MI_A64_BLR ||
                op == MI_A64_TLS_ADDR || op == MI_X64_CALL ||
                op == MI_X64_CALL_IND || op == MI_X64_TLS_ADDR) {
                flags = (uint8_t)(flags | LOOP_BLK_CALL);
            }
            if (mopcode_is_switch_tbl(op)) {
                flags = (uint8_t)(flags | LOOP_BLK_SWITCH);
                fn_est_insts += 16u;
            } else if (op == MI_A64_ATOMIC_CAS || op == MI_X64_ATOMIC_CAS) {
                fn_est_insts += 10u;
            } else if (op == MI_A64_ATOMIC_RMW || op == MI_X64_ATOMIC_RMW ||
                       op == MI_A64_TLS_ADDR || op == MI_X64_TLS_ADDR) {
                fn_est_insts += 6u;
            } else if (op == MI_A64_SYM_ADDR || op == MI_A64_TBZ || op == MI_A64_TBNZ) {
                fn_est_insts += 2u;
            } else if (op == MI_A64_MOV_SP && (ins->aux_id == 2u || ins->aux_id == 3u)) {
                fn_est_insts += 14u;
            } else {
                fn_est_insts += 1u;
            }
            if (allow_vec32 && loop_align_is_vec_op(ins)) {
                flags = (uint8_t)(flags | LOOP_BLK_VEC);
            }
        }
        if (last_op == MI_NOP || !mopcode_is_uncond_term(last_op)) {
            flags = (uint8_t)(flags | LOOP_BLK_FALL);
        }
        blk_insts[b] = ic;
        blk_flags[b] = flags;
    }

    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        fn_est_insts += (uint64_t)jt->num_entries + 1u;
        for (uint32_t k = 0u; k < jt->num_entries; ++k) {
            uint32_t raw = jt->targets[k];
            if (raw < nb) {
                uint32_t dst = blk_redir ? blk_redir[raw] : raw;
                if (dst < nb) blk_flags[dst] = (uint8_t)(blk_flags[dst] | LOOP_BLK_JT_TGT);
            }
        }
        if (!jt->skip_bounds_check && jt->default_blk < nb) {
            uint32_t def = blk_redir ? blk_redir[jt->default_blk] : jt->default_blk;
            if (def < nb) blk_flags[def] = (uint8_t)(blk_flags[def] | LOOP_BLK_JT_TGT);
        }
    }

    /* Dispatcher / massive-function gate: skip loop alignment when > 64 KB est. */
    if (fn_est_insts > LOOP_ALIGN_MAX_FN_EST_INSTS) {
        free(blk_insts);
        free(blk_flags);
        return align_log2;
    }

    uint32_t *next_unskip = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *prev_unskip = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *succ_off    = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *pred_off    = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *edge_mark   = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    if (!next_unskip || !prev_unskip || !succ_off || !pred_off || !edge_mark) abort();

    uint32_t cur_n = nb;
    for (uint32_t b = nb; b-- > 0u; ) {
        next_unskip[b] = cur_n;
        if (!(blk_skip && blk_skip[b])) cur_n = b;
    }
    uint32_t cur_p = nb;
    for (uint32_t b = 0u; b < nb; ++b) {
        prev_unskip[b] = cur_p;
        if (!(blk_skip && blk_skip[b])) cur_p = b;
    }

    LoopCfgBuild g;
    memset(&g, 0, sizeof(g));
    g.succ_off  = succ_off;
    g.pred_off  = pred_off;
    g.edge_mark = edge_mark;
    loop_cfg_scan_edges(&g, mf, blk_redir, blk_skip, blk_flags, next_unskip);

    uint32_t *succ_adj = NULL;
    uint32_t *pred_adj = NULL;
    uint32_t *rpo      = NULL;
    uint32_t *rpo_num  = NULL;
    uint32_t *dfs_stk  = NULL;
    uint32_t *idom     = NULL;
    uint8_t  *vis      = NULL;

    if (g.total_edges == 0u) goto cleanup;

    for (uint32_t b = 0u; b < nb; ++b) {
        succ_off[b + 1u] += succ_off[b];
        pred_off[b + 1u] += pred_off[b];
    }
    succ_adj = (uint32_t *)malloc((size_t)g.total_edges * sizeof(uint32_t));
    pred_adj = (uint32_t *)malloc((size_t)g.total_edges * sizeof(uint32_t));
    if (!succ_adj || !pred_adj) abort();

    memset(edge_mark, 0, (size_t)nb * sizeof(uint32_t));
    g.succ_adj = succ_adj;
    g.pred_adj = pred_adj;
    g.fill     = true;
    loop_cfg_scan_edges(&g, mf, blk_redir, blk_skip, blk_flags, next_unskip);
    for (uint32_t b = nb; b > 0u; --b) {
        succ_off[b] = succ_off[b - 1u];
        pred_off[b] = pred_off[b - 1u];
    }
    succ_off[0] = 0u;
    pred_off[0] = 0u;

    /* Iterative DFS from block 0 -> Reverse Postorder (RPO). */
    rpo     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    rpo_num = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    dfs_stk = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    idom    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    vis     = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!rpo || !rpo_num || !dfs_stk || !idom || !vis) abort();

    for (uint32_t b = 0u; b < nb; ++b) rpo_num[b] = UINT32_MAX;
    uint32_t sp = 1u, post_cnt = 0u;
    vis[0]     = 1u;
    dfs_stk[0] = 0u;
    idom[0]    = succ_off[0]; /* temporarily used as DFS edge iterator */
    while (sp > 0u) {
        uint32_t u  = dfs_stk[sp - 1u];
        uint32_t ei = idom[u];
        if (ei < succ_off[u + 1u]) {
            idom[u] = ei + 1u;
            uint32_t v = succ_adj[ei];
            if (!vis[v]) {
                vis[v]        = 1u;
                idom[v]       = succ_off[v];
                dfs_stk[sp++] = v;
            }
        } else {
            sp--;
            rpo[post_cnt++] = u;
        }
    }
    if (post_cnt <= 1u) goto cleanup;

    for (uint32_t i = 0u; i < post_cnt / 2u; ++i) {
        uint32_t tmp = rpo[i];
        rpo[i] = rpo[post_cnt - 1u - i];
        rpo[post_cnt - 1u - i] = tmp;
    }
    for (uint32_t i = 0u; i < post_cnt; ++i) rpo_num[rpo[i]] = i;

    /* Cooper-Harvey-Kennedy exact immediate dominators. */
    for (uint32_t b = 0u; b < nb; ++b) idom[b] = UINT32_MAX;
    idom[0] = 0u;
    bool changed = true;
    for (uint32_t iter = 0u; changed && iter < 64u; ++iter) {
        changed = false;
        for (uint32_t ri = 1u; ri < post_cnt; ++ri) {
            uint32_t b = rpo[ri];
            uint32_t new_idom = UINT32_MAX;
            for (uint32_t pe = pred_off[b]; pe < pred_off[b + 1u]; ++pe) {
                uint32_t p = pred_adj[pe];
                if (idom[p] == UINT32_MAX) continue;
                if (new_idom == UINT32_MAX) {
                    new_idom = p;
                } else {
                    uint32_t f1 = p;
                    uint32_t f2 = new_idom;
                    while (f1 != f2) {
                        while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                        while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                    }
                    new_idom = f1;
                }
            }
            if (new_idom != UINT32_MAX && new_idom != idom[b]) {
                idom[b] = new_idom;
                changed = true;
            }
        }
    }
    if (changed) goto cleanup;

    /* Mark every true natural-loop header (dominates at least one reachable predecessor). */
    memset(vis, 0, (size_t)nb * sizeof(uint8_t));
    for (uint32_t ri = 1u; ri < post_cnt; ++ri) {
        uint32_t h = rpo[ri];
        for (uint32_t pe = pred_off[h]; pe < pred_off[h + 1u]; ++pe) {
            uint32_t p = pred_adj[pe];
            if (rpo_num[p] != UINT32_MAX && loop_cfg_dominates(h, p, idom, rpo_num)) {
                vis[h] = 1u;
                break;
            }
        }
    }

    /* Collect exact natural loop L(h) for each header; retain up to top-16 smallest innermost. */
    typedef struct {
        uint32_t blk;
        uint32_t insts;
        uint8_t  log2;
    } LoopCand;

    LoopCand top[LOOP_ALIGN_MAX_HEADERS];
    uint32_t ntop = 0u;
    memset(edge_mark, 0, (size_t)nb * sizeof(uint32_t));
    uint32_t stamp = 0u;

    for (uint32_t h = 1u; h < nb; ++h) {
        if (!vis[h]) continue;
        if ((blk_flags[h] & (LOOP_BLK_JT_TGT | LOOP_BLK_CALL | LOOP_BLK_SWITCH)) != 0u) continue;
        uint32_t body_insts = blk_insts[h];
        if (body_insts > max_loop_insts) continue;
        bool has_vec = ((blk_flags[h] & LOOP_BLK_VEC) != 0u);

        stamp++;
        edge_mark[h] = stamp;
        uint32_t wtop = 0u;
        bool reject = false;
        for (uint32_t pe = pred_off[h]; pe < pred_off[h + 1u]; ++pe) {
            uint32_t p = pred_adj[pe];
            if (rpo_num[p] != UINT32_MAX && loop_cfg_dominates(h, p, idom, rpo_num)) {
                if (edge_mark[p] != stamp) {
                    edge_mark[p]    = stamp;
                    dfs_stk[wtop++] = p;
                }
            }
        }
        while (wtop > 0u && !reject) {
            uint32_t u = dfs_stk[--wtop];
            if (vis[u] || (blk_flags[u] & (LOOP_BLK_CALL | LOOP_BLK_SWITCH)) != 0u) {
                reject = true;
                break;
            }
            body_insts += blk_insts[u];
            if (body_insts > max_loop_insts) {
                reject = true;
                break;
            }
            if ((blk_flags[u] & LOOP_BLK_VEC) != 0u) has_vec = true;
            for (uint32_t pe = pred_off[u]; pe < pred_off[u + 1u]; ++pe) {
                uint32_t q = pred_adj[pe];
                if (rpo_num[q] != UINT32_MAX && edge_mark[q] != stamp) {
                    edge_mark[q]    = stamp;
                    dfs_stk[wtop++] = q;
                }
            }
        }
        if (reject || body_insts == 0u) continue;

        /* Do not insert alignment NOPs on a hot fallthrough edge from inside the loop. */
        uint32_t pb = prev_unskip[h];
        if (pb < nb && edge_mark[pb] == stamp) {
            bool pb_to_h = false;
            for (uint32_t pe = pred_off[h]; pe < pred_off[h + 1u]; ++pe) {
                if (pred_adj[pe] == pb) { pb_to_h = true; break; }
            }
            if (pb_to_h) continue;
        }

        LoopCand c;
        c.blk   = h;
        c.insts = body_insts;
        c.log2  = (allow_vec32 && has_vec && body_insts <= LOOP_ALIGN_MAX_VEC32_INSTS) ? 5u : 4u;
        if (ntop < LOOP_ALIGN_MAX_HEADERS) {
            top[ntop++] = c;
        } else {
            uint32_t wi = 0u;
            for (uint32_t i = 1u; i < ntop; ++i) {
                if (top[i].insts > top[wi].insts ||
                    (top[i].insts == top[wi].insts && top[i].blk > top[wi].blk)) {
                    wi = i;
                }
            }
            if (c.insts < top[wi].insts ||
                (c.insts == top[wi].insts && c.blk < top[wi].blk)) {
                top[wi] = c;
            }
        }
    }

    for (uint32_t i = 0u; i < ntop; ++i) {
        align_log2[top[i].blk] = top[i].log2;
    }

cleanup:
    free(vis);
    free(idom);
    free(dfs_stk);
    free(rpo_num);
    free(rpo);
    free(pred_adj);
    free(succ_adj);
    free(edge_mark);
    free(pred_off);
    free(succ_off);
    free(prev_unskip);
    free(next_unskip);
    free(blk_flags);
    free(blk_insts);
    return align_log2;
}

PirAsmTailPlan pir_asm_plan_block_tail(const MBlock *blk, const uint32_t *blk_redir,
                                       uint32_t next_b, uint32_t nb) {
    PirAsmTailPlan p;
    p.last_idx      = UINT32_MAX;
    p.prev_idx      = UINT32_MAX;
    p.skip_last_jmp = false;
    p.invert_br     = false;
    p.inv_tgt_blk   = UINT32_MAX;

    for (uint32_t j = blk->insts.len; j-- > 0u; ) {
        if (blk->insts.data[j].op == MI_NOP) continue;
        if (p.last_idx == UINT32_MAX) {
            p.last_idx = j;
        } else {
            p.prev_idx = j;
            break;
        }
    }
    if (p.last_idx == UINT32_MAX || next_b >= nb) return p;

    const MInst *last = &blk->insts.data[p.last_idx];
    if (last->op != MI_AVR_JMP || last->op_count < 1u || last->ops[0].kind != MOP_BLOCK) return p;

    uint32_t raw_fb = last->ops[0].u.block_id;
    uint32_t f_b    = (blk_redir && raw_fb < nb) ? blk_redir[raw_fb] : raw_fb;
    if (f_b == next_b) {
        p.skip_last_jmp = true;
        return p;
    }
    if (p.prev_idx != UINT32_MAX) {
        const MInst *prev = &blk->insts.data[p.prev_idx];
        MOpcode pop = prev->op;
        if (pop == MI_AVR_BR_CMP || pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z) {
            uint32_t t_op_idx = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
            if (prev->op_count > t_op_idx && prev->ops[t_op_idx].kind == MOP_BLOCK) {
                uint32_t raw_tb = prev->ops[t_op_idx].u.block_id;
                uint32_t t_b    = (blk_redir && raw_tb < nb) ? blk_redir[raw_tb] : raw_tb;
                if (t_b == next_b) {
                    p.invert_br     = true;
                    p.inv_tgt_blk   = f_b;
                    p.skip_last_jmp = true;
                }
            }
        }
    }
    return p;
}

PirCmpImmKind pir_asm_norm_cmp_imm16(MCond cc, uint8_t w, uint16_t raw_imm,
                                     MCond *out_cc, uint16_t *out_imm) {
    uint16_t imm  = (w == 1u) ? (uint16_t)(raw_imm & 0xFFu) : raw_imm;
    uint16_t smax = (w == 1u) ? 0x007Fu : 0x7FFFu;
    uint16_t smin = (w == 1u) ? 0x0080u : 0x8000u;
    uint16_t umax = (w == 1u) ? 0x00FFu : 0xFFFFu;
    *out_cc  = cc;
    *out_imm = imm;
    switch (cc) {
        case MCOND_EQ:
        case MCOND_NE:
            return PIR_CMP_NORMAL;
        case MCOND_LT:
            if (imm == smin) return PIR_CMP_ALWAYS_FALSE;
            return PIR_CMP_NORMAL;
        case MCOND_GE:
            if (imm == smin) return PIR_CMP_ALWAYS_TRUE;
            return PIR_CMP_NORMAL;
        case MCOND_GT:
            if (imm == smax) return PIR_CMP_ALWAYS_FALSE;
            *out_cc  = MCOND_GE;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return PIR_CMP_NORMAL;
        case MCOND_LE:
            if (imm == smax) return PIR_CMP_ALWAYS_TRUE;
            *out_cc  = MCOND_LT;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return PIR_CMP_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return PIR_CMP_ALWAYS_FALSE;
            return PIR_CMP_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return PIR_CMP_ALWAYS_TRUE;
            return PIR_CMP_NORMAL;
        case MCOND_HI:
            if (imm == umax) return PIR_CMP_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_cc  = MCOND_NE;
                *out_imm = 0u;
                return PIR_CMP_NORMAL;
            }
            *out_cc  = MCOND_CS;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return PIR_CMP_NORMAL;
        case MCOND_LS:
            if (imm == umax) return PIR_CMP_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_cc  = MCOND_EQ;
                *out_imm = 0u;
                return PIR_CMP_NORMAL;
            }
            *out_cc  = MCOND_CC;
            *out_imm = (uint16_t)((imm + 1u) & umax);
            return PIR_CMP_NORMAL;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return PIR_CMP_NORMAL;
    }
    return PIR_CMP_NORMAL;
}

void pir_asm_emit_jtables(FILE *out, const PirTargetSpec *target, const MFunc *mf,
                          const uint32_t *blk_redir) {
    const char *lp = pir_asm_lbl_pfx(target);
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        fputs("\t.p2align 2\n", out);
        fprintf(out, "%sJT%u_%u:\n", lp, mf->fn_index, j);
        for (uint32_t k = 0u; k < jt->num_entries; ++k) {
            uint32_t raw_dst = jt->targets[k];
            uint32_t dst = (blk_redir && raw_dst < mf->blocks.len) ? blk_redir[raw_dst] : raw_dst;
            fprintf(out, "\t.long %sBB%u_%u - %sJT%u_%u\n",
                    lp, mf->fn_index, dst, lp, mf->fn_index, j);
        }
    }
}

void pir_asm_emit_unwind_table(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                               const uint32_t *lpads, uint32_t lpad_count) {
    const char *lp = pir_asm_lbl_pfx(target);
    fputs("\t.p2align 2\n", out);
    fprintf(out, "%sUW_%u:\n", lp, fn_index);
    fprintf(out, "\t.long %u\n", lpad_count);
    for (uint32_t u = 0u; u < lpad_count; ++u) {
        fprintf(out, "\t.long %sUWB_%u_%u - %sUW_%u\n", lp, fn_index, u, lp, fn_index);
        fprintf(out, "\t.long %sUWE_%u_%u - %sUW_%u\n", lp, fn_index, u, lp, fn_index);
        fprintf(out, "\t.long %u\n", lpads[u]);
    }
}

static bool global_has_reloc(const PirGlobal *g) {
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        if (g->items[k].kind == PIR_GITEM_RELOC) return true;
    }
    return false;
}

static uint64_t compute_global_bytes(const PirModule *mod, const PirTargetSpec *target,
                                     const PirGlobal *g) {
    if (g->has_type && (g->type.kind == PIR_TYPE_SCALAR || g->type.kind == PIR_TYPE_VECTOR)) {
        PirTypeLayout ly = pir_type_layout(mod, target, g->type);
        return ly.size > 0u ? ly.size : 1u;
    }
    uint64_t tot = 0u;
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *gi = &g->items[k];
        switch (gi->kind) {
            case PIR_GITEM_BYTES: tot += gi->len; break;
            case PIR_GITEM_ZERO:  tot += gi->len > 0u ? gi->len : 1u; break;
            case PIR_GITEM_INT:
                tot += (gi->item_scalar != PIR_SCALAR_VOID)
                       ? (pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u) : 1u;
                break;
            case PIR_GITEM_FLOAT:
                tot += (gi->item_scalar != PIR_SCALAR_VOID)
                       ? (pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u) : 8u;
                break;
            case PIR_GITEM_RELOC: tot += target->ptr_bytes; break;
            case PIR_GITEM_REL32: tot += 4u; break;
        }
    }
    return tot > 0u ? tot : 1u;
}

static void emit_reloc_ptr(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                           const PirGlobalItem *gi, PirAsmNeedsQuoteFn arch_needs_quote) {
    if (target->ptr_bytes == 2u) {
        if (target->arch == PIR_ARCH_AVR && pir_obj_mod_is_func_sym(mod, gi->sym_name)) {
            fputs("\t.short pm(", out);
            pir_asm_emit_sym(out, target, gi->sym_name, NULL, arch_needs_quote);
            fputs(")\n", out);
            return;
        }
        fputs("\t.short ", out);
    } else {
        fputs(target->ptr_bytes == 4u ? "\t.long " : "\t.quad ", out);
    }
    pir_asm_emit_sym(out, target, gi->sym_name, NULL, arch_needs_quote);
    if (gi->sym_offset != 0) {
        fprintf(out, " + %" PRId64 "\n", gi->sym_offset);
    } else {
        fputc('\n', out);
    }
}

static void emit_scalar_gitem(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                              PirScalarType sc, uint64_t sz, const PirGlobalItem *gi,
                              PirAsmNeedsQuoteFn arch_needs_quote) {
    if (gi->kind == PIR_GITEM_INT) {
        if (pir_scalar_is_float(sc)) {
            uint64_t fb = pir_gitem_float_bits(gi, sc);
            if (sc == PIR_SCALAR_F16)      fprintf(out, "\t.short 0x%04x\n", (unsigned)(fb & 0xFFFFu));
            else if (sc == PIR_SCALAR_F32) fprintf(out, "\t.long %" PRIu32 "\n", (uint32_t)(fb & 0xFFFFFFFFu));
            else                           fprintf(out, "\t.quad %" PRIu64 "\n", fb);
        } else if (sz == 16u) {
            uint64_t lo = gi->int_lo;
            uint64_t hi = gi->int_hi;
            if (gi->int_neg) {
                lo = UINT64_C(0) - lo;
                hi = ~hi + (lo == 0u ? 1u : 0u);
            }
            if (target->is_big_endian) {
                fprintf(out, "\t.quad %" PRIu64 "\n\t.quad %" PRIu64 "\n", hi, lo);
            } else {
                fprintf(out, "\t.quad %" PRIu64 "\n\t.quad %" PRIu64 "\n", lo, hi);
            }
        } else {
            uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
            if (sz == 1u)      fprintf(out, "\t.byte %" PRIu64 "\n", x & 0xFFu);
            else if (sz == 2u) fprintf(out, "\t.short %" PRIu64 "\n", x & 0xFFFFu);
            else if (sz == 4u) fprintf(out, "\t.long %" PRIu64 "\n", x & 0xFFFFFFFFu);
            else               fprintf(out, "\t.quad %" PRIu64 "\n", x);
        }
    } else if (gi->kind == PIR_GITEM_FLOAT) {
        uint64_t fb = pir_gitem_float_bits(gi, sc);
        if (sz == 2u)      fprintf(out, "\t.short 0x%04x\n", (unsigned)(fb & 0xFFFFu));
        else if (sz == 4u) fprintf(out, "\t.long %" PRIu32 "\n", (uint32_t)(fb & 0xFFFFFFFFu));
        else               fprintf(out, "\t.quad %" PRIu64 "\n", fb);
    } else if (gi->kind == PIR_GITEM_RELOC) {
        emit_reloc_ptr(out, mod, target, gi, arch_needs_quote);
    } else if (gi->kind == PIR_GITEM_ZERO) {
        fprintf(out, "\t.zero %" PRIu64 "\n", gi->len > 0u ? gi->len : sz);
    }
}

static void emit_global_data_items(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                   const PirGlobal *g, PirAsmNeedsQuoteFn arch_needs_quote) {
    if (g->is_zeroinit) {
        uint64_t sz = compute_global_bytes(mod, target, g);
        fprintf(out, "\t.zero %" PRIu64 "\n", sz);
        return;
    }
    if (g->has_type && g->type.kind == PIR_TYPE_VECTOR) {
        if (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO) {
            uint64_t sz = compute_global_bytes(mod, target, g);
            fprintf(out, "\t.zero %" PRIu64 "\n", sz);
            return;
        }
        PirScalarType elem = pir_vec_elem_scalar(g->type.u.vec);
        uint32_t lanes = pir_vec_lanes(g->type.u.vec);
        uint64_t esz = pir_scalar_bits(elem, target->ptr_bytes) / 8u;
        for (uint32_t l = 0u; l < lanes; ++l) {
            if (l < g->item_count) {
                emit_scalar_gitem(out, mod, target, elem, esz, &g->items[l], arch_needs_quote);
            } else {
                fprintf(out, "\t.zero %" PRIu64 "\n", esz);
            }
        }
        return;
    }
    if (g->has_type && g->type.kind == PIR_TYPE_SCALAR && g->item_count == 1u) {
        PirTypeLayout ly = pir_type_layout(mod, target, g->type);
        emit_scalar_gitem(out, mod, target, g->type.u.scalar, ly.size, &g->items[0], arch_needs_quote);
        return;
    }

    bool emitted_any = false;
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *gi = &g->items[k];
        switch (gi->kind) {
            case PIR_GITEM_BYTES:
                for (uint64_t bi = 0u; bi < gi->len; ++bi) {
                    fprintf(out, "\t.byte %u\n", (unsigned)gi->bytes[bi]);
                    emitted_any = true;
                }
                break;
            case PIR_GITEM_ZERO:
                fprintf(out, "\t.zero %" PRIu64 "\n", gi->len > 0u ? gi->len : 1u);
                emitted_any = true;
                break;
            case PIR_GITEM_INT: {
                if (gi->item_scalar != PIR_SCALAR_VOID) {
                    uint64_t sz = pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u;
                    emit_scalar_gitem(out, mod, target, gi->item_scalar, sz, gi, arch_needs_quote);
                } else {
                    uint8_t b = (uint8_t)(gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo);
                    fprintf(out, "\t.byte %u\n", (unsigned)b);
                }
                emitted_any = true;
                break;
            }
            case PIR_GITEM_FLOAT:
                if (gi->item_scalar != PIR_SCALAR_VOID) {
                    uint64_t sz = pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u;
                    emit_scalar_gitem(out, mod, target, gi->item_scalar, sz, gi, arch_needs_quote);
                } else {
                    fprintf(out, "\t.quad %" PRIu64 "\n", gi->float_bits);
                }
                emitted_any = true;
                break;
            case PIR_GITEM_RELOC:
                emit_reloc_ptr(out, mod, target, gi, arch_needs_quote);
                emitted_any = true;
                break;
            case PIR_GITEM_REL32:
                fputs("\t.long ", out);
                pir_asm_emit_sym(out, target, gi->sym_name, NULL, arch_needs_quote);
                if (gi->sym_offset > 0)      fprintf(out, " + %" PRId64, gi->sym_offset);
                else if (gi->sym_offset < 0) fprintf(out, " - %" PRIu64, UINT64_C(0) - (uint64_t)gi->sym_offset);
                fputs(" - ", out);
                pir_asm_emit_sym(out, target, gi->rel_base, NULL, arch_needs_quote);
                fputc('\n', out);
                emitted_any = true;
                break;
        }
    }
    if (!emitted_any) {
        fputs("\t.zero 1\n", out);
    }
}

static void emit_weak_extern_sym(FILE *out, const PirTargetSpec *target,
                                 const char *name, PirAsmNeedsQuoteFn arch_needs_quote) {
    if (pir_asm_is_macho(target)) {
        fputs("\t.weak_reference ", out);
    } else {
        fputs("\t.weak ", out);
    }
    pir_asm_emit_sym(out, target, name, NULL, arch_needs_quote);
    fputc('\n', out);
}

bool pir_asm_emit_globals(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                          PirAsmNeedsQuoteFn arch_needs_quote) {
    /* Emit weak extern directives for undefined weak functions and globals. */
    bool emitted_weak_ref = false;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *fn = &mod->funcs.data[i];
        if (fn->linkage == PIR_LINK_EXTERN && fn->is_weak_extern) {
            emit_weak_extern_sym(out, target, fn->name, arch_needs_quote);
            emitted_weak_ref = true;
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->linkage == PIR_LINK_EXTERN && g->is_weak_extern) {
            emit_weak_extern_sym(out, target, g->name, arch_needs_quote);
            emitted_weak_ref = true;
        }
    }
    if (emitted_weak_ref) fputc('\n', out);

    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        uint32_t al = g->align;
        if (al == 0u) {
            if (g->has_type) {
                PirTypeLayout ly = pir_type_layout(mod, target, g->type);
                al = ly.align > 0u ? ly.align : 1u;
            } else {
                al = 1u;
            }
        }
        uint32_t p2 = pir_asm_log2_align(al);
        bool all_zero = pir_global_is_all_zero(g);
        uint64_t sz = compute_global_bytes(mod, target, g);

        /* Darwin Mach-O TLS: __DATA,__thread_vars descriptor + __thread_data / .tbss backing.
         * Use 'l_' (linker-visible private local, NOT 'L' assembler-local) so ld64
         * preserves per-variable offsets in __thread_data/__thread_bss. */
        if (pir_asm_is_macho(target) && g->seg == PIR_GSEG_TLS) {
            char tlv_init_lbl[64];
            snprintf(tlv_init_lbl, sizeof(tlv_init_lbl), "l_pir_tlv_init_%u$tlv$init", i);
            if (all_zero) {
                fprintf(out, "\t.tbss %s, %" PRIu64 ", %u\n", tlv_init_lbl, sz, p2);
            } else {
                fprintf(out, "\t.section __DATA,__thread_data,thread_local_regular\n");
                if (p2 > 0u) fprintf(out, "\t.p2align %u\n", p2);
                fprintf(out, "%s:\n", tlv_init_lbl);
                emit_global_data_items(out, mod, target, g, arch_needs_quote);
            }
            fprintf(out, "\t.section __DATA,__thread_vars,thread_local_variables\n");
            fprintf(out, "\t.p2align 3\n");
            pir_asm_emit_linkage(out, target, g->linkage, g->name, arch_needs_quote);
            pir_asm_emit_sym(out, target, g->name, NULL, arch_needs_quote);
            fputs(":\n", out);
            fprintf(out, "\t.quad __tlv_bootstrap\n");
            fprintf(out, "\t.quad 0\n");
            fprintf(out, "\t.quad %s\n\n", tlv_init_lbl);
            continue;
        }

        /* Mach-O zeroinit mutable data in default section -> .zerofill __DATA,__bss */
        if (pir_asm_is_macho(target) && g->seg == PIR_GSEG_DATA && all_zero &&
            (!g->section || g->section[0] == '\0') &&
            (g->linkage == PIR_LINK_INTERNAL || g->linkage == PIR_LINK_EXPORT ||
             g->linkage == PIR_LINK_HIDDEN)) {
            pir_asm_emit_linkage(out, target, g->linkage, g->name, arch_needs_quote);
            fputs("\t.zerofill __DATA,__bss,", out);
            pir_asm_emit_sym(out, target, g->name, NULL, arch_needs_quote);
            fprintf(out, ",%" PRIu64 ",%u\n\n", sz, p2);
            continue;
        }

        bool has_rel = global_has_reloc(g);
        if (target && target->arch == PIR_ARCH_AVR && g->addrspace == 1u &&
            (!g->section || g->section[0] == '\0')) {
            fputs("\t.section .progmem.data,\"a\",@progbits\n", out);
        } else {
            pir_asm_emit_section_directive(out, mod, target, g->section, g->seg, has_rel, all_zero, false);
        }
        pir_asm_emit_linkage(out, target, g->linkage, g->name, arch_needs_quote);
        if (p2 > 0u) fprintf(out, "\t.p2align %u\n", p2);
        pir_asm_emit_sym(out, target, g->name, NULL, arch_needs_quote);
        fputs(":\n", out);
        emit_global_data_items(out, mod, target, g, arch_needs_quote);
        fputc('\n', out);
    }

    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const PirAlias *al = &mod->aliases.data[i];
        pir_asm_emit_linkage(out, target, al->linkage, al->name, arch_needs_quote);
        fputs("\t.set ", out);
        pir_asm_emit_sym(out, target, al->name, NULL, arch_needs_quote);
        fputs(", ", out);
        pir_asm_emit_sym(out, target, al->target, NULL, arch_needs_quote);
        fputc('\n', out);
    }
    if (mod->aliases.len > 0u) fputc('\n', out);

    for (uint32_t i = 0u; i < mod->module_asms.len; ++i) {
        fputs(mod->module_asms.data[i], out);
        fputc('\n', out);
    }
    if (mod->module_asms.len > 0u) fputc('\n', out);

    return true;
}

static uint16_t dwarf_lang_code(const char *lang) {
    if (!lang) return 0x000Cu; /* DW_LANG_C99 */
    static const struct { const char *name; uint16_t code; } LANGS[] = {
        { "c",     0x000Cu }, { "c99",   0x000Cu },
        { "c11",   0x001Du }, { "c17",   0x001Du },
        { "c++",   0x0021u }, { "cpp",   0x0021u },
        { "rust",  0x001Cu },
        { "ada",   0x000Du }, { "ada83", 0x000Du },
        { "swift", 0x001Eu },
        { "zig",   0x0027u },
        { "d",     0x0013u },
        { "go",    0x0016u },
    };
    for (size_t i = 0u; i < sizeof(LANGS) / sizeof(LANGS[0]); ++i) {
        if (strcmp(lang, LANGS[i].name) == 0) return LANGS[i].code;
    }
    return 0x000Cu;
}

static uint8_t dwarf_ate_code(PirDbgBaseEnc enc) {
    switch (enc) {
        case PIR_DBG_ENC_ADDRESS:  return 1u;  /* DW_ATE_address */
        case PIR_DBG_ENC_BOOL:     return 2u;  /* DW_ATE_boolean */
        case PIR_DBG_ENC_FLOAT:    return 4u;  /* DW_ATE_float */
        case PIR_DBG_ENC_SIGNED:   return 5u;  /* DW_ATE_signed */
        case PIR_DBG_ENC_CHAR:     return 6u;  /* DW_ATE_signed_char */
        case PIR_DBG_ENC_UNSIGNED: return 7u;  /* DW_ATE_unsigned */
        case PIR_DBG_ENC_UTF:      return 16u; /* DW_ATE_UTF */
    }
    return 5u;
}

static void emit_dwarf_addr_dir(FILE *out, const PirTargetSpec *target, const char *expr) {
    if (target->ptr_bytes == 8u)      fprintf(out, "\t.quad %s\n", expr);
    else if (target->ptr_bytes == 4u) fprintf(out, "\t.long %s\n", expr);
    else                              fprintf(out, "\t.short %s\n", expr);
}

static void eb_push_u8(uint8_t *buf, uint32_t *len, uint32_t cap, uint8_t b) {
    if (*len < cap) buf[(*len)++] = b;
}

static void eb_push_uleb(uint8_t *buf, uint32_t *len, uint32_t cap, uint64_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7u;
        if (v != 0u) b |= 0x80u;
        eb_push_u8(buf, len, cap, b);
    } while (v != 0u);
}

static void eb_push_sleb(uint8_t *buf, uint32_t *len, uint32_t cap, int64_t v) {
    bool more = true;
    while (more) {
        uint8_t b = (uint8_t)((uint64_t)v & 0x7Fu);
        v >>= 7;
        if ((v == 0 && (b & 0x40u) == 0u) || (v == -1 && (b & 0x40u) != 0u)) {
            more = false;
        } else {
            b |= 0x80u;
        }
        eb_push_u8(buf, len, cap, b);
    }
}

static bool dwarf_reg_for_preg(PirArch arch, MPReg p, uint32_t *out_reg) {
    if (arch == PIR_ARCH_ARM64) {
        if (p <= 31u) {
            *out_reg = (uint32_t)p;
            return true;
        }
        if (a64_is_fp_preg(p)) {
            *out_reg = 64u + (uint32_t)(p - 32u);
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_X86_64) {
        static const uint32_t X64_GP_DWARF[16] = {
            0u, 2u, 1u, 3u, 7u, 6u, 4u, 5u,
            8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u
        };
        if (p < 16u) {
            *out_reg = X64_GP_DWARF[p];
            return true;
        }
        if (x64_is_fp_preg(p)) {
            *out_reg = 17u + (uint32_t)(p - 32u);
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_RV64) {
        if (p < 32u) {
            *out_reg = (uint32_t)p;
            return true;
        }
        if (rv32_is_fp_preg(p)) {
            *out_reg = 32u + (uint32_t)(p - 32u);
            return true;
        }
        return false;
    }
    return false;
}

static bool cv_reg_for_preg(PirArch arch, MPReg p, uint16_t *out_reg) {
    if (arch == PIR_ARCH_X86_64) {
        static const uint16_t X64_GP_CV[16] = {
            328u, 330u, 331u, 329u, 335u, 334u, 332u, 333u,
            336u, 337u, 338u, 339u, 340u, 341u, 342u, 343u
        };
        if (p < 16u) {
            *out_reg = X64_GP_CV[p];
            return true;
        }
        if (x64_is_fp_preg(p)) {
            *out_reg = (uint16_t)(154u + (uint32_t)(p - 32u));
            return true;
        }
    }
    return false;
}

static void eb_push_plus_const(uint8_t *buf, uint32_t *len, uint32_t cap, int64_t off) {
    if (off == 0) return;
    if (off > 0) {
        eb_push_u8(buf, len, cap, 0x23u); /* DW_OP_plus_uconst */
        eb_push_uleb(buf, len, cap, (uint64_t)off);
    } else {
        eb_push_u8(buf, len, cap, 0x11u); /* DW_OP_consts */
        eb_push_sleb(buf, len, cap, off);
        eb_push_u8(buf, len, cap, 0x22u); /* DW_OP_plus */
    }
}

static void eb_push_reg_loc(uint8_t *buf, uint32_t *len, uint32_t cap, uint32_t dreg) {
    if (dreg < 32u) {
        eb_push_u8(buf, len, cap, (uint8_t)(0x50u + dreg)); /* DW_OP_reg0..31 */
    } else {
        eb_push_u8(buf, len, cap, 0x90u); /* DW_OP_regx */
        eb_push_uleb(buf, len, cap, (uint64_t)dreg);
    }
}

static void eb_push_breg(uint8_t *buf, uint32_t *len, uint32_t cap, uint32_t dreg, int64_t off) {
    if (dreg < 32u) {
        eb_push_u8(buf, len, cap, (uint8_t)(0x70u + dreg)); /* DW_OP_breg0..31 */
        eb_push_sleb(buf, len, cap, off);
    } else {
        eb_push_u8(buf, len, cap, 0x92u); /* DW_OP_bregx */
        eb_push_uleb(buf, len, cap, (uint64_t)dreg);
        eb_push_sleb(buf, len, cap, off);
    }
}

static void pir_asm_resolve_func_dbg_vars(PirAsmBaseCtx *bctx, const PirModule *mod,
                                          const PirTargetSpec *target, const MFunc *mf) {
    if (!bctx || !bctx->var_locs || !mf || mf->dbg_vars.len == 0u) return;

    /* Conservatively bound emitted function byte size for CodeView 16-bit cbRange safety. */
    uint64_t est_bytes = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        est_bytes += (uint64_t)mf->blocks.data[b].insts.len * 32u;
    }
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        est_bytes += (uint64_t)mf->jtables.data[j].num_entries * 4u + 16u;
    }
    bool cv_large_func = (est_bytes > 0xE000u);

    for (uint32_t i = 0u; i < mf->dbg_vars.len; ++i) {
        const MVarBinding *b = &mf->dbg_vars.data[i];
        if (b->dbg_var == PIR_INVALID_ID || b->dbg_var >= bctx->var_locs_len) continue;
        if (mod->dbg_recs.data[b->dbg_var].kind != PIR_DBG_VAR) continue;

        uint8_t tmp[64];
        uint32_t tlen = 0u;
        const uint32_t cap = (uint32_t)sizeof(tmp);
        PirCvLocKind cv_kind = PIR_CV_LOC_NONE;
        int32_t cv_fp_off = 0;
        uint16_t cv_reg = 0u;

        bool has_deref_or_add = b->is_deref;
        bool has_piece = false;
        for (uint32_t ei = 0u; ei < b->expr_count; ++ei) {
            if (b->exprs[ei].kind == PIR_DBG_EXPR_DEREF ||
                b->exprs[ei].kind == PIR_DBG_EXPR_PLUS_CONST) {
                has_deref_or_add = true;
            } else if (b->exprs[ei].kind == PIR_DBG_EXPR_PIECE) {
                has_piece = true;
            }
        }

        if (b->kind == MVAR_LOC_SLOT) {
            if (b->slot_id >= mf->slots.len) continue;
            int64_t off = mf->slots.data[b->slot_id].fp_offset + b->disp;
            eb_push_u8(tmp, &tlen, cap, 0x91u); /* DW_OP_fbreg */
            eb_push_sleb(tmp, &tlen, cap, off);
            if (!has_deref_or_add && !has_piece && off >= INT32_MIN && off <= INT32_MAX) {
                cv_kind   = PIR_CV_LOC_FP_REL;
                cv_fp_off = (int32_t)off;
            }
            for (uint32_t ei = 0u; ei < b->expr_count; ++ei) {
                const PirDbgExprOp *e = &b->exprs[ei];
                if (e->kind == PIR_DBG_EXPR_DEREF) {
                    eb_push_u8(tmp, &tlen, cap, 0x06u); /* DW_OP_deref */
                } else if (e->kind == PIR_DBG_EXPR_PLUS_CONST) {
                    eb_push_plus_const(tmp, &tlen, cap, e->imm);
                } else if (e->kind == PIR_DBG_EXPR_PIECE) {
                    eb_push_u8(tmp, &tlen, cap, 0x93u); /* DW_OP_piece */
                    eb_push_uleb(tmp, &tlen, cap, (uint64_t)((e->bits + 7u) / 8u));
                }
            }
        } else if (b->kind == MVAR_LOC_VREG) {
            if (b->vreg >= mf->vregs.len) continue;
            const MVRegInfo *vi = &mf->vregs.data[b->vreg];
            if (vi->assigned_preg != MREG_NONE) {
                uint32_t dreg = 0u;
                if (!dwarf_reg_for_preg(target->arch, vi->assigned_preg, &dreg)) continue;
                if (!has_deref_or_add) {
                    eb_push_reg_loc(tmp, &tlen, cap, dreg);
                    if (!has_piece && cv_reg_for_preg(target->arch, vi->assigned_preg, &cv_reg)) {
                        cv_kind = PIR_CV_LOC_REG;
                    }
                    for (uint32_t ei = 0u; ei < b->expr_count; ++ei) {
                        if (b->exprs[ei].kind == PIR_DBG_EXPR_PIECE) {
                            eb_push_u8(tmp, &tlen, cap, 0x93u);
                            eb_push_uleb(tmp, &tlen, cap, (uint64_t)((b->exprs[ei].bits + 7u) / 8u));
                        }
                    }
                } else {
                    eb_push_breg(tmp, &tlen, cap, dreg, 0);
                    bool is_mem_addr = b->is_deref;
                    bool emitted_stack_val = false;
                    for (uint32_t ei = 0u; ei < b->expr_count; ++ei) {
                        const PirDbgExprOp *e = &b->exprs[ei];
                        if (e->kind == PIR_DBG_EXPR_DEREF) {
                            if (!is_mem_addr) {
                                /* First deref on a value register turns value into memory address. */
                                is_mem_addr = true;
                            } else {
                                eb_push_u8(tmp, &tlen, cap, 0x06u); /* DW_OP_deref */
                            }
                        } else if (e->kind == PIR_DBG_EXPR_PLUS_CONST) {
                            eb_push_plus_const(tmp, &tlen, cap, e->imm);
                        } else if (e->kind == PIR_DBG_EXPR_PIECE) {
                            if (!is_mem_addr && !emitted_stack_val) {
                                eb_push_u8(tmp, &tlen, cap, 0x9Fu); /* DW_OP_stack_value */
                                emitted_stack_val = true;
                            }
                            eb_push_u8(tmp, &tlen, cap, 0x93u); /* DW_OP_piece */
                            eb_push_uleb(tmp, &tlen, cap, (uint64_t)((e->bits + 7u) / 8u));
                        }
                    }
                    if (!is_mem_addr && !emitted_stack_val) {
                        eb_push_u8(tmp, &tlen, cap, 0x9Fu); /* DW_OP_stack_value */
                    }
                }
            } else if (vi->spill_slot >= 0 && (uint32_t)vi->spill_slot < mf->slots.len) {
                int64_t off = mf->slots.data[(uint32_t)vi->spill_slot].fp_offset;
                eb_push_u8(tmp, &tlen, cap, 0x91u); /* DW_OP_fbreg */
                eb_push_sleb(tmp, &tlen, cap, off);
                bool ptr_in_slot = b->is_deref;
                if (ptr_in_slot) {
                    eb_push_u8(tmp, &tlen, cap, 0x06u); /* DW_OP_deref: load ptr from spill slot */
                }
                if (!has_deref_or_add && !has_piece && off >= INT32_MIN && off <= INT32_MAX) {
                    cv_kind   = PIR_CV_LOC_FP_REL;
                    cv_fp_off = (int32_t)off;
                }
                bool is_mem_addr = true;
                bool loaded_val  = false;
                bool emitted_stack_val = false;
                for (uint32_t ei = 0u; ei < b->expr_count; ++ei) {
                    const PirDbgExprOp *e = &b->exprs[ei];
                    if (e->kind == PIR_DBG_EXPR_DEREF) {
                        eb_push_u8(tmp, &tlen, cap, 0x06u);
                        is_mem_addr = true;
                    } else if (e->kind == PIR_DBG_EXPR_PLUS_CONST) {
                        if (!ptr_in_slot && !loaded_val) {
                            eb_push_u8(tmp, &tlen, cap, 0x06u); /* load scalar value from spill slot */
                            loaded_val = true;
                            is_mem_addr = false;
                        }
                        eb_push_plus_const(tmp, &tlen, cap, e->imm);
                    } else if (e->kind == PIR_DBG_EXPR_PIECE) {
                        if (!is_mem_addr && !emitted_stack_val) {
                            eb_push_u8(tmp, &tlen, cap, 0x9Fu);
                            emitted_stack_val = true;
                        }
                        eb_push_u8(tmp, &tlen, cap, 0x93u);
                        eb_push_uleb(tmp, &tlen, cap, (uint64_t)((e->bits + 7u) / 8u));
                    }
                }
                if (!is_mem_addr && !emitted_stack_val) {
                    eb_push_u8(tmp, &tlen, cap, 0x9Fu);
                }
            } else {
                continue;
            }
        } else if (b->kind == MVAR_LOC_IMM) {
            eb_push_u8(tmp, &tlen, cap, 0x11u); /* DW_OP_consts */
            eb_push_sleb(tmp, &tlen, cap, b->imm);
            bool emitted_stack_val = false;
            for (uint32_t ei = 0u; ei < b->expr_count; ++ei) {
                const PirDbgExprOp *e = &b->exprs[ei];
                if (e->kind == PIR_DBG_EXPR_PLUS_CONST) {
                    eb_push_plus_const(tmp, &tlen, cap, e->imm);
                } else if (e->kind == PIR_DBG_EXPR_PIECE) {
                    if (!emitted_stack_val) {
                        eb_push_u8(tmp, &tlen, cap, 0x9Fu); /* DW_OP_stack_value */
                        emitted_stack_val = true;
                    }
                    eb_push_u8(tmp, &tlen, cap, 0x93u); /* DW_OP_piece */
                    eb_push_uleb(tmp, &tlen, cap, (uint64_t)((e->bits + 7u) / 8u));
                }
            }
            if (!emitted_stack_val) {
                eb_push_u8(tmp, &tlen, cap, 0x9Fu); /* DW_OP_stack_value */
            }
        } else {
            continue;
        }

        if (tlen == 0u || tlen > sizeof(tmp)) continue;
        PirResolvedVarLoc *dst = &bctx->var_locs[b->dbg_var];
        bool is_param = (mod->dbg_recs.data[b->dbg_var].u.var.arg > 0u);
        if (has_piece && dst->has_pieces) {
            if ((uint32_t)dst->dwarf_len + tlen <= (uint32_t)sizeof(dst->dwarf_expr)) {
                memcpy(dst->dwarf_expr + dst->dwarf_len, tmp, tlen);
                dst->dwarf_len = (uint8_t)(dst->dwarf_len + tlen);
            }
        } else if (dst->dwarf_len == 0u || (!is_param && !has_piece)) {
            memcpy(dst->dwarf_expr, tmp, tlen);
            dst->dwarf_len     = (uint8_t)tlen;
            dst->has_pieces    = has_piece;
            dst->cv_kind       = cv_kind;
            dst->cv_fp_off     = cv_fp_off;
            dst->cv_reg        = cv_reg;
            dst->cv_large_func = cv_large_func;
        }
    }
}

static uint8_t dwarf_frame_base_op(const PirTargetSpec *target) {
    if (target->arch == PIR_ARCH_ARM64)  return 0x6Du; /* DW_OP_reg29 (x29) */
    if (target->arch == PIR_ARCH_X86_64) return 0x56u; /* DW_OP_reg6  (rbp) */
    if (target->arch == PIR_ARCH_RV64)   return 0x58u; /* DW_OP_reg8  (s0/fp) */
    return 0x9Cu; /* DW_OP_call_frame_cfa */
}

static void emit_dwarf_exprloc(FILE *out, const uint8_t *bytes, uint8_t len) {
    fprintf(out, "\t.byte %u", (unsigned)len);
    for (uint8_t k = 0u; k < len; ++k) {
        fprintf(out, ", 0x%02x", (unsigned)bytes[k]);
    }
    fputc('\n', out);
}

static void emit_dwarf_scope_vars(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                  const char *lp, const char *w32, uint32_t fi,
                                  PirDbgId scope_id, const PirResolvedVarLoc *var_locs, uint32_t var_locs_len,
                                  const uint32_t *first_child, const uint32_t *next_sib) {
    uint32_t nrecs = mod->dbg_recs.len;
    if (scope_id >= nrecs) return;
    for (uint32_t i = first_child[scope_id]; i != PIR_INVALID_ID; i = next_sib[i]) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        if (r->kind == PIR_DBG_VAR) {
            bool has_loc = (var_locs && i < var_locs_len && var_locs[i].dwarf_len > 0u);
            if (has_loc) {
                fprintf(out, "\t.byte %u\n", r->u.var.arg > 0u ? 32u : 31u);
                emit_dwarf_exprloc(out, var_locs[i].dwarf_expr, var_locs[i].dwarf_len);
            } else {
                fprintf(out, "\t.byte %u\n", r->u.var.arg > 0u ? 23u : 22u);
            }
            fputs("\t.asciz ", out);
            pir_asm_emit_escaped_cstr(out, r->u.var.name ? r->u.var.name : "");
            fputc('\n', out);
            fprintf(out, "\t%s %spir_die_%u - %spir_cu_hdr\n", w32, lp, r->u.var.type_id, lp);
            fprintf(out, "\t%s %u\n", w32, mod->files.len > 0u ? pir_asm_dwarf_file_num(mod, r->u.var.file) : 0u);
            fprintf(out, "\t%s %u\n", w32, r->u.var.line);
        } else if (r->kind == PIR_DBG_SCOPE) {
            bool has_ch = (first_child[i] != PIR_INVALID_ID);
            char bbuf[48];
            snprintf(bbuf, sizeof(bbuf), "%sfunc_begin%u", lp, fi);
            fprintf(out, "\t.byte %u\n", has_ch ? 26u : 42u);
            emit_dwarf_addr_dir(out, target, bbuf);
            fprintf(out, "\t%s %sfunc_end%u - %sfunc_begin%u\n", w32, lp, fi, lp, fi);
            if (has_ch) {
                emit_dwarf_scope_vars(out, mod, target, lp, w32, fi, i, var_locs, var_locs_len,
                                      first_child, next_sib);
                fprintf(out, "\t.byte 0\n");
            }
        }
    }
}

static void emit_dwarf_debug_info(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                  const PirResolvedVarLoc *var_locs, uint32_t var_locs_len,
                                  PirAsmNeedsQuoteFn needs_quote) {
    const char *lp = pir_asm_lbl_pfx(target);
    bool is_macho = pir_asm_is_macho(target);
    const char *pb = pir_asm_elf_type_pfx(target);
    const char *w32 = (target->arch == PIR_ARCH_AVR) ? ".4byte" : ".long";
    uint8_t fb_op = dwarf_frame_base_op(target);

    if (is_macho) {
        fprintf(out, "\t.section __DWARF,__debug_abbrev,regular,debug\n");
    } else {
        fprintf(out, "\t.section .debug_abbrev,\"\",%sprogbits\n", pb);
    }
    fprintf(out, "%spir_abbrev:\n", lp);
    /* 1: DW_TAG_compile_unit (17), children=1 */
    fprintf(out, "\t.byte 1, 17, 1\n");
    fprintf(out, "\t.byte 37, 8, 19, 5, 3, 8, 27, 8, 16, 23, 0, 0\n");
    /* 2: DW_TAG_subprogram (46), void, children=1, with DW_AT_frame_base (64, 24) */
    fprintf(out, "\t.byte 2, 46, 1\n");
    fprintf(out, "\t.byte 17, 1, 18, 6, 64, 24, 3, 8, 58, 6, 59, 6, 0, 0\n");
    /* 3: DW_TAG_base_type (36), children=0 */
    fprintf(out, "\t.byte 3, 36, 0\n");
    fprintf(out, "\t.byte 3, 8, 62, 11, 11, 6, 0, 0\n");
    /* 4: DW_TAG_pointer_type (15) with base type */
    fprintf(out, "\t.byte 4, 15, 0\n");
    fprintf(out, "\t.byte 73, 19, 11, 6, 0, 0\n");
    /* 5: DW_TAG_pointer_type (15) void* */
    fprintf(out, "\t.byte 5, 15, 0\n");
    fprintf(out, "\t.byte 11, 6, 0, 0\n");
    /* 6: DW_TAG_typedef (22) with base */
    fprintf(out, "\t.byte 6, 22, 0\n");
    fprintf(out, "\t.byte 3, 8, 73, 19, 0, 0\n");
    /* 7..10: const(38), volatile(53), restrict(55), reference(16) */
    fprintf(out, "\t.byte 7, 38, 0, 73, 19, 0, 0\n");
    fprintf(out, "\t.byte 8, 53, 0, 73, 19, 0, 0\n");
    fprintf(out, "\t.byte 9, 55, 0, 73, 19, 0, 0\n");
    fprintf(out, "\t.byte 10, 16, 0, 73, 19, 11, 6, 0, 0\n");
    /* 11: DW_TAG_array_type (1), children=1 */
    fprintf(out, "\t.byte 11, 1, 1, 73, 19, 0, 0\n");
    /* 12: DW_TAG_subrange_type (33), count + lower_bound */
    fprintf(out, "\t.byte 12, 33, 0, 55, 7, 34, 7, 0, 0\n");
    /* 13..15: struct(19), union(23), class(2), children=1 */
    fprintf(out, "\t.byte 13, 19, 1, 3, 8, 11, 7, 58, 6, 59, 6, 0, 0\n");
    fprintf(out, "\t.byte 14, 23, 1, 3, 8, 11, 7, 58, 6, 59, 6, 0, 0\n");
    fprintf(out, "\t.byte 15, 2, 1, 3, 8, 11, 7, 58, 6, 59, 6, 0, 0\n");
    /* 16: DW_TAG_member (13) */
    fprintf(out, "\t.byte 16, 13, 0, 3, 8, 73, 19, 56, 6, 0, 0\n");
    /* 17: DW_TAG_enumeration_type (4), children=1 */
    fprintf(out, "\t.byte 17, 4, 1, 3, 8, 73, 19, 11, 7, 58, 6, 59, 6, 0, 0\n");
    /* 18: DW_TAG_enumerator (40) */
    fprintf(out, "\t.byte 18, 40, 0, 3, 8, 28, 7, 0, 0\n");
    /* 19: DW_TAG_subroutine_type (21) with ret, children=1 */
    fprintf(out, "\t.byte 19, 21, 1, 73, 19, 0, 0\n");
    /* 20: DW_TAG_formal_parameter (5) type-only (for subroutine_type) */
    fprintf(out, "\t.byte 20, 5, 0, 73, 19, 0, 0\n");
    /* 21: DW_TAG_subroutine_type (21) void, children=1 */
    fprintf(out, "\t.byte 21, 21, 1, 0, 0\n");
    /* 22: DW_TAG_variable (52) without location */
    fprintf(out, "\t.byte 22, 52, 0, 3, 8, 73, 19, 58, 6, 59, 6, 0, 0\n");
    /* 23: DW_TAG_formal_parameter (5) named without location */
    fprintf(out, "\t.byte 23, 5, 0, 3, 8, 73, 19, 58, 6, 59, 6, 0, 0\n");
    /* 24: DW_TAG_namespace (57), children=0 */
    fprintf(out, "\t.byte 24, 57, 0, 3, 8, 58, 6, 59, 6, 0, 0\n");
    /* 25: DW_TAG_subprogram (46) with ret type, children=1, with DW_AT_frame_base (64, 24) */
    fprintf(out, "\t.byte 25, 46, 1\n");
    fprintf(out, "\t.byte 17, 1, 18, 6, 64, 24, 3, 8, 58, 6, 59, 6, 73, 19, 0, 0\n");
    /* 26: DW_TAG_lexical_block (11), children=1, with low_pc/high_pc */
    fprintf(out, "\t.byte 26, 11, 1, 17, 1, 18, 6, 0, 0\n");
    /* 27: DW_TAG_variable (52) global with DW_OP_addr location */
    fprintf(out, "\t.byte 27, 52, 0, 3, 8, 73, 19, 58, 6, 59, 6, 63, 12, 2, 24, 0, 0\n");
    /* 28: DW_TAG_subrange_type (33) constrained (name, type, lower_bound, upper_bound=47) */
    fprintf(out, "\t.byte 28, 33, 0, 3, 8, 73, 19, 34, 7, 47, 7, 0, 0\n");
    /* 29: DW_TAG_member (13) bitfield (name, type, bit_size=13, data_bit_offset=107) */
    fprintf(out, "\t.byte 29, 13, 0, 3, 8, 73, 19, 13, 6, 107, 6, 0, 0\n");
    /* 30: DW_TAG_typedef (22) void */
    fprintf(out, "\t.byte 30, 22, 0, 3, 8, 0, 0\n");
    /* 31: DW_TAG_variable (52) WITH DW_AT_location (2, 24) */
    fprintf(out, "\t.byte 31, 52, 0, 2, 24, 3, 8, 73, 19, 58, 6, 59, 6, 0, 0\n");
    /* 32: DW_TAG_formal_parameter (5) named WITH DW_AT_location (2, 24) */
    fprintf(out, "\t.byte 32, 5, 0, 2, 24, 3, 8, 73, 19, 58, 6, 59, 6, 0, 0\n");
    /* 33: DW_TAG_subprogram (46), void, children=0, with DW_AT_frame_base */
    fprintf(out, "\t.byte 33, 46, 0\n");
    fprintf(out, "\t.byte 17, 1, 18, 6, 64, 24, 3, 8, 58, 6, 59, 6, 0, 0\n");
    /* 34: DW_TAG_subprogram (46) with ret type, children=0, with DW_AT_frame_base */
    fprintf(out, "\t.byte 34, 46, 0\n");
    fprintf(out, "\t.byte 17, 1, 18, 6, 64, 24, 3, 8, 58, 6, 59, 6, 73, 19, 0, 0\n");
    /* 35: DW_TAG_array_type (1), children=0 */
    fprintf(out, "\t.byte 35, 1, 0, 73, 19, 0, 0\n");
    /* 36..38: struct(19), union(23), class(2), children=0 */
    fprintf(out, "\t.byte 36, 19, 0, 3, 8, 11, 7, 58, 6, 59, 6, 0, 0\n");
    fprintf(out, "\t.byte 37, 23, 0, 3, 8, 11, 7, 58, 6, 59, 6, 0, 0\n");
    fprintf(out, "\t.byte 38, 2, 0, 3, 8, 11, 7, 58, 6, 59, 6, 0, 0\n");
    /* 39: DW_TAG_enumeration_type (4), children=0 */
    fprintf(out, "\t.byte 39, 4, 0, 3, 8, 73, 19, 11, 7, 58, 6, 59, 6, 0, 0\n");
    /* 40: DW_TAG_subroutine_type (21) with ret, children=0 */
    fprintf(out, "\t.byte 40, 21, 0, 73, 19, 0, 0\n");
    /* 41: DW_TAG_subroutine_type (21) void, children=0 */
    fprintf(out, "\t.byte 41, 21, 0, 0, 0\n");
    /* 42: DW_TAG_lexical_block (11), children=0, with low_pc/high_pc */
    fprintf(out, "\t.byte 42, 11, 0, 17, 1, 18, 6, 0, 0\n");
    /* 43: DW_TAG_compile_unit (17), children=1, with low_pc/high_pc */
    fprintf(out, "\t.byte 43, 17, 1\n");
    fprintf(out, "\t.byte 37, 8, 19, 5, 3, 8, 27, 8, 16, 23, 17, 1, 18, 6, 0, 0\n");
    /* 44: DW_TAG_compile_unit (17), children=0 */
    fprintf(out, "\t.byte 44, 17, 0\n");
    fprintf(out, "\t.byte 37, 8, 19, 5, 3, 8, 27, 8, 16, 23, 0, 0\n");
    fprintf(out, "\t.byte 0\n");

    if (is_macho) {
        fprintf(out, "\t.section __DWARF,__debug_info,regular,debug\n");
    } else {
        fprintf(out, "\t.section .debug_info,\"\",%sprogbits\n", pb);
    }

    const PirDbgRec *cu_rec = NULL;
    bool has_cu_children = false;
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        PirDbgKind k = mod->dbg_recs.data[i].kind;
        if (k == PIR_DBG_CU && !cu_rec) cu_rec = &mod->dbg_recs.data[i];
        if (k == PIR_DBG_BASE || k == PIR_DBG_DERIVED || k == PIR_DBG_ARRAY ||
            k == PIR_DBG_COMPOSITE || k == PIR_DBG_ENUM || k == PIR_DBG_SUBRANGE ||
            k == PIR_DBG_FUNC_TYPE || k == PIR_DBG_NAMESPACE) {
            has_cu_children = true;
        }
    }
    uint32_t first_fn = UINT32_MAX, last_fn = UINT32_MAX;
    bool all_default_sec = true;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (!f->is_defined || f->naked_asm != NULL) continue;
        has_cu_children = true;
        if (f->section && f->section[0] != '\0') all_default_sec = false;
        if (first_fn == UINT32_MAX) first_fn = fi;
        last_fn = fi;
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage != PIR_LINK_EXTERN && g->dbg_id != PIR_INVALID_ID && g->seg != PIR_GSEG_TLS &&
            mod->dbg_recs.data[g->dbg_id].kind == PIR_DBG_GLOBAL) {
            has_cu_children = true;
        }
    }
    bool cu_has_pc_range = (first_fn != UINT32_MAX && all_default_sec);

    fprintf(out, "%spir_cu_hdr:\n", lp);
    fprintf(out, "\t%s %spir_cu_end - %spir_cu_start\n", w32, lp, lp);
    fprintf(out, "%spir_cu_start:\n", lp);
    fprintf(out, "\t.short 4\n");
    if (is_macho) fprintf(out, "\t%s 0\n", w32);
    else          fprintf(out, "\t%s %spir_abbrev\n", w32, lp);
    fprintf(out, "\t.byte %u\n", (unsigned)target->ptr_bytes);

    /* CU DIE (abbrev 43 with low/high pc, 1 without, or 44 childless) */
    fprintf(out, "\t.byte %u\n", !has_cu_children ? 44u : (cu_has_pc_range ? 43u : 1u));
    fputs("\t.asciz ", out);
    pir_asm_emit_escaped_cstr(out, (cu_rec && cu_rec->u.cu.producer) ? cu_rec->u.cu.producer : "pirc 1.0");
    fputc('\n', out);
    fprintf(out, "\t.short %u\n", (unsigned)dwarf_lang_code(cu_rec ? cu_rec->u.cu.lang : NULL));
    fputs("\t.asciz ", out);
    pir_asm_emit_escaped_cstr(out, mod->files.len > 0u ? mod->files.data[0].path : "<pir>");
    fputc('\n', out);
    fputs("\t.asciz ", out);
    pir_asm_emit_escaped_cstr(out, (cu_rec && cu_rec->u.cu.dir) ? cu_rec->u.cu.dir : ".");
    fputc('\n', out);
    fprintf(out, "\t%s 0\n", w32); /* DW_AT_stmt_list */
    if (has_cu_children && cu_has_pc_range) {
        char cbuf[48];
        snprintf(cbuf, sizeof(cbuf), "%sfunc_begin%u", lp, first_fn);
        emit_dwarf_addr_dir(out, target, cbuf);
        if (is_macho) {
            fprintf(out, "%spir_cu_size = %sfunc_end%u - %sfunc_begin%u\n",
                    lp, lp, last_fn, lp, first_fn);
            fprintf(out, "\t%s %spir_cu_size\n", w32, lp);
        } else {
            fprintf(out, "\t%s %sfunc_end%u - %sfunc_begin%u\n", w32, lp, last_fn, lp, first_fn);
        }
    }

    /* Emit all debug type & namespace DIEs with CU-relative labels %spir_die_<i>. */
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        switch (r->kind) {
            case PIR_DBG_BASE:
                fprintf(out, "%spir_die_%u:\n\t.byte 3\n\t.asciz ", lp, i);
                pir_asm_emit_escaped_cstr(out, r->u.base.name ? r->u.base.name : "int");
                fprintf(out, "\n\t.byte %u\n\t%s %u\n",
                        (unsigned)dwarf_ate_code(r->u.base.enc), w32, (r->u.base.bits + 7u) / 8u);
                break;
            case PIR_DBG_DERIVED: {
                uint32_t bsz = r->u.derived.bits > 0u ? (r->u.derived.bits + 7u) / 8u : (uint32_t)target->ptr_bytes;
                fprintf(out, "%spir_die_%u:\n", lp, i);
                if (r->u.derived.dkind == PIR_DBG_DER_PTR) {
                    if (r->u.derived.base == PIR_INVALID_ID) {
                        fprintf(out, "\t.byte 5\n\t%s %u\n", w32, bsz);
                    } else {
                        fprintf(out, "\t.byte 4\n\t%s %spir_die_%u - %spir_cu_hdr\n\t%s %u\n",
                                w32, lp, r->u.derived.base, lp, w32, bsz);
                    }
                } else if (r->u.derived.dkind == PIR_DBG_DER_TYPEDEF) {
                    if (r->u.derived.base == PIR_INVALID_ID) {
                        fprintf(out, "\t.byte 30\n\t.asciz ");
                        pir_asm_emit_escaped_cstr(out, r->u.derived.name ? r->u.derived.name : "");
                        fputc('\n', out);
                    } else {
                        fprintf(out, "\t.byte 6\n\t.asciz ");
                        pir_asm_emit_escaped_cstr(out, r->u.derived.name ? r->u.derived.name : "");
                        fprintf(out, "\n\t%s %spir_die_%u - %spir_cu_hdr\n", w32, lp, r->u.derived.base, lp);
                    }
                } else if (r->u.derived.dkind == PIR_DBG_DER_REF) {
                    fprintf(out, "\t.byte 10\n\t%s %spir_die_%u - %spir_cu_hdr\n\t%s %u\n",
                            w32, lp, r->u.derived.base != PIR_INVALID_ID ? r->u.derived.base : 0u, lp, w32, bsz);
                } else {
                    uint32_t ab = (r->u.derived.dkind == PIR_DBG_DER_CONST) ? 7u
                                : (r->u.derived.dkind == PIR_DBG_DER_VOLATILE) ? 8u : 9u;
                    fprintf(out, "\t.byte %u\n\t%s %spir_die_%u - %spir_cu_hdr\n",
                            ab, w32, lp, r->u.derived.base != PIR_INVALID_ID ? r->u.derived.base : 0u, lp);
                }
                break;
            }
            case PIR_DBG_ARRAY:
                fprintf(out, "%spir_die_%u:\n\t.byte %u\n\t%s %spir_die_%u - %spir_cu_hdr\n",
                        lp, i, r->u.array.has_len ? 11u : 35u, w32, lp, r->u.array.elem, lp);
                if (r->u.array.has_len) {
                    fprintf(out, "\t.byte 12\n\t.quad %" PRIu64 "\n\t.quad %" PRId64 "\n",
                            r->u.array.len, r->u.array.has_lower ? r->u.array.lower : (int64_t)0);
                    fprintf(out, "\t.byte 0\n");
                }
                break;
            case PIR_DBG_COMPOSITE: {
                bool has_m = (r->u.composite.member_count > 0u);
                uint32_t ab = (r->u.composite.ckind == PIR_DBG_COMP_UNION) ? (has_m ? 14u : 37u)
                            : (r->u.composite.ckind == PIR_DBG_COMP_CLASS) ? (has_m ? 15u : 38u)
                            : (has_m ? 13u : 36u);
                fprintf(out, "%spir_die_%u:\n\t.byte %u\n\t.asciz ", lp, i, ab);
                pir_asm_emit_escaped_cstr(out, r->u.composite.name ? r->u.composite.name : "");
                fprintf(out, "\n\t.quad %" PRIu64 "\n\t%s %u\n\t%s %u\n",
                        r->u.composite.bytes, w32,
                        mod->files.len > 0u ? pir_asm_dwarf_file_num(mod, r->u.composite.file) : 0u,
                        w32, r->u.composite.line);
                if (has_m) {
                    for (uint32_t m = 0u; m < r->u.composite.member_count; ++m) {
                        const PirDbgMember *mb = &r->u.composite.members[m];
                        fprintf(out, "\t.byte %u\n\t.asciz ", mb->has_bitfield ? 29u : 16u);
                        pir_asm_emit_escaped_cstr(out, mb->name ? mb->name : "");
                        fprintf(out, "\n\t%s %spir_die_%u - %spir_cu_hdr\n", w32, lp, mb->type_id, lp);
                        if (mb->has_bitfield) {
                            fprintf(out, "\t%s %u\n\t%s %u\n",
                                    w32, mb->bit_size, w32, (uint32_t)(mb->offset * 8u + mb->bit_offset));
                        } else {
                            fprintf(out, "\t%s %u\n", w32, (uint32_t)mb->offset);
                        }
                    }
                    fprintf(out, "\t.byte 0\n");
                }
                break;
            }
            case PIR_DBG_ENUM: {
                bool has_v = (r->u.en.variant_count > 0u);
                fprintf(out, "%spir_die_%u:\n\t.byte %u\n\t.asciz ", lp, i, has_v ? 17u : 39u);
                pir_asm_emit_escaped_cstr(out, r->u.en.name ? r->u.en.name : "");
                fprintf(out, "\n\t%s %spir_die_%u - %spir_cu_hdr\n\t.quad %" PRIu64 "\n\t%s %u\n\t%s %u\n",
                        w32, lp, r->u.en.base, lp, r->u.en.bytes, w32,
                        mod->files.len > 0u ? pir_asm_dwarf_file_num(mod, r->u.en.file) : 0u,
                        w32, r->u.en.line);
                if (has_v) {
                    for (uint32_t v = 0u; v < r->u.en.variant_count; ++v) {
                        const PirDbgVariant *vr = &r->u.en.variants[v];
                        fprintf(out, "\t.byte 18\n\t.asciz ");
                        pir_asm_emit_escaped_cstr(out, vr->name ? vr->name : "");
                        fprintf(out, "\n\t.quad %" PRId64 "\n", vr->value);
                    }
                    fprintf(out, "\t.byte 0\n");
                }
                break;
            }
            case PIR_DBG_SUBRANGE:
                fprintf(out, "%spir_die_%u:\n\t.byte 28\n\t.asciz ", lp, i);
                pir_asm_emit_escaped_cstr(out, r->u.subrange.name ? r->u.subrange.name : "");
                fprintf(out, "\n\t%s %spir_die_%u - %spir_cu_hdr\n\t.quad %" PRId64 "\n\t.quad %" PRId64 "\n",
                        w32, lp, r->u.subrange.base, lp, r->u.subrange.lo, r->u.subrange.hi);
                break;
            case PIR_DBG_FUNC_TYPE: {
                bool has_p = (r->u.func_type.param_count > 0u);
                fprintf(out, "%spir_die_%u:\n", lp, i);
                if (r->u.func_type.ret != PIR_INVALID_ID) {
                    fprintf(out, "\t.byte %u\n\t%s %spir_die_%u - %spir_cu_hdr\n",
                            has_p ? 19u : 40u, w32, lp, r->u.func_type.ret, lp);
                } else {
                    fprintf(out, "\t.byte %u\n", has_p ? 21u : 41u);
                }
                if (has_p) {
                    for (uint32_t p = 0u; p < r->u.func_type.param_count; ++p) {
                        fprintf(out, "\t.byte 20\n\t%s %spir_die_%u - %spir_cu_hdr\n", w32, lp, r->u.func_type.params[p], lp);
                    }
                    fprintf(out, "\t.byte 0\n");
                }
                break;
            }
            case PIR_DBG_NAMESPACE:
                fprintf(out, "%spir_die_%u:\n\t.byte 24\n\t.asciz ", lp, i);
                pir_asm_emit_escaped_cstr(out, r->u.ns.name ? r->u.ns.name : "");
                fprintf(out, "\n\t%s %u\n\t%s %u\n",
                        w32, mod->files.len > 0u ? pir_asm_dwarf_file_num(mod, r->u.ns.file) : 0u,
                        w32, r->u.ns.line);
                break;
            case PIR_DBG_NONE: case PIR_DBG_CU: case PIR_DBG_FUNC:
            case PIR_DBG_SCOPE: case PIR_DBG_LOC: case PIR_DBG_GLOBAL: case PIR_DBG_VAR:
                break;
        }
    }

    /* Emit global variable DIEs (abbrev 27 with DW_OP_addr). */
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN || g->dbg_id == PIR_INVALID_ID || g->seg == PIR_GSEG_TLS) continue;
        const PirDbgRec *r = &mod->dbg_recs.data[g->dbg_id];
        if (r->kind != PIR_DBG_GLOBAL) continue;
        fprintf(out, "\t.byte 27\n\t.asciz ");
        pir_asm_emit_escaped_cstr(out, r->u.global.name ? r->u.global.name : g->name);
        fprintf(out, "\n\t%s %spir_die_%u - %spir_cu_hdr\n\t%s %u\n\t%s %u\n\t.byte %u\n",
                w32, lp, r->u.global.type_id, lp, w32,
                mod->files.len > 0u ? pir_asm_dwarf_file_num(mod, r->u.global.file) : 0u,
                w32, r->u.global.line, g->linkage == PIR_LINK_INTERNAL ? 0u : 1u);
        fprintf(out, "\t.byte %u, 3\n", (unsigned)(1u + target->ptr_bytes)); /* DW_FORM_exprloc: len, DW_OP_addr */
        if (target->ptr_bytes == 8u)      fputs("\t.quad ", out);
        else if (target->ptr_bytes == 4u) fputs("\t.long ", out);
        else                              fputs("\t.short ", out);
        pir_asm_emit_sym(out, target, g->name, NULL, needs_quote);
        fputc('\n', out);
    }

    /* Build flat parent->children adjacency lists once in O(N_dbg_recs) preserving ascending order. */
    uint32_t nrecs = mod->dbg_recs.len;
    uint32_t *first_child = nrecs ? (uint32_t *)malloc((size_t)nrecs * sizeof(uint32_t)) : NULL;
    uint32_t *next_sib    = nrecs ? (uint32_t *)malloc((size_t)nrecs * sizeof(uint32_t)) : NULL;
    if (nrecs && (!first_child || !next_sib)) abort();
    for (uint32_t i = 0u; i < nrecs; ++i) {
        first_child[i] = PIR_INVALID_ID;
        next_sib[i]    = PIR_INVALID_ID;
    }
    for (uint32_t i = nrecs; i-- > 0u; ) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        PirDbgId par = PIR_INVALID_ID;
        if (r->kind == PIR_DBG_VAR)        par = r->u.var.scope;
        else if (r->kind == PIR_DBG_SCOPE) par = r->u.scope.parent;
        if (par < nrecs) {
            next_sib[i]      = first_child[par];
            first_child[par] = i;
        }
    }

    /* Emit subprogram DIEs with DW_AT_frame_base and child parameters, locals, and lexical blocks. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (!f->is_defined || f->naked_asm != NULL) continue;
        const PirDbgRec *fr = (f->dbg_id != PIR_INVALID_ID && f->dbg_id < nrecs)
                                  ? &mod->dbg_recs.data[f->dbg_id] : NULL;
        PirDbgId ret_tid = PIR_INVALID_ID;
        if (fr && fr->kind == PIR_DBG_FUNC && fr->u.func.type_id < nrecs &&
            mod->dbg_recs.data[fr->u.func.type_id].kind == PIR_DBG_FUNC_TYPE) {
            ret_tid = mod->dbg_recs.data[fr->u.func.type_id].u.func_type.ret;
        }
        bool has_ch = (fr != NULL && first_child && first_child[f->dbg_id] != PIR_INVALID_ID);
        uint32_t sp_ab = (ret_tid != PIR_INVALID_ID) ? (has_ch ? 25u : 34u) : (has_ch ? 2u : 33u);
        fprintf(out, "\t.byte %u\n", sp_ab);
        char bbuf[48];
        snprintf(bbuf, sizeof(bbuf), "%sfunc_begin%u", lp, fi);
        emit_dwarf_addr_dir(out, target, bbuf);
        fprintf(out, "\t%s %sfunc_end%u - %sfunc_begin%u\n", w32, lp, fi, lp, fi);
        fprintf(out, "\t.byte 1, 0x%02x\n", (unsigned)fb_op); /* DW_AT_frame_base */
        fputs("\t.asciz ", out);
        pir_asm_emit_escaped_cstr(out, (fr && fr->u.func.name) ? fr->u.func.name : f->name);
        fputc('\n', out);
        fprintf(out, "\t%s %u\n", w32,
                mod->files.len > 0u ? (fr ? pir_asm_dwarf_file_num(mod, fr->u.func.file) : 1u) : 0u);
        fprintf(out, "\t%s %u\n", w32, fr ? fr->u.func.line : 0u);
        if (ret_tid != PIR_INVALID_ID) {
            fprintf(out, "\t%s %spir_die_%u - %spir_cu_hdr\n", w32, lp, ret_tid, lp);
        }
        if (has_ch) {
            emit_dwarf_scope_vars(out, mod, target, lp, w32, fi, f->dbg_id, var_locs, var_locs_len,
                                  first_child, next_sib);
            fprintf(out, "\t.byte 0\n"); /* end subprogram children */
        }
    }
    free(first_child);
    free(next_sib);
    if (has_cu_children) {
        fprintf(out, "\t.byte 0\n"); /* end CU children */
    }
    fprintf(out, "%spir_cu_end:\n", lp);
}

static uint32_t cv_builtin_type(const PirDbgRec *r) {
    if (!r || r->kind != PIR_DBG_BASE) return 0x0003u; /* T_VOID */
    switch (r->u.base.enc) {
        case PIR_DBG_ENC_BOOL:     return 0x0030u; /* T_BOOL08 */
        case PIR_DBG_ENC_CHAR:     return 0x0010u; /* T_CHAR */
        case PIR_DBG_ENC_UTF:      return (r->u.base.bits <= 8u) ? 0x0020u : (r->u.base.bits <= 16u ? 0x007Au : 0x007Bu);
        case PIR_DBG_ENC_FLOAT:    return (r->u.base.bits <= 32u) ? 0x0040u : 0x0041u;
        case PIR_DBG_ENC_SIGNED:
            if (r->u.base.bits <= 8u)  return 0x0068u;
            if (r->u.base.bits <= 16u) return 0x0072u;
            if (r->u.base.bits <= 32u) return 0x0074u;
            return 0x0076u;
        case PIR_DBG_ENC_UNSIGNED:
            if (r->u.base.bits <= 8u)  return 0x0069u;
            if (r->u.base.bits <= 16u) return 0x0073u;
            if (r->u.base.bits <= 32u) return 0x0075u;
            return 0x0077u;
        case PIR_DBG_ENC_ADDRESS:  return 0x0603u; /* T_64PVOID */
    }
    return 0x0074u;
}

static size_t cv_numeric_leaf_bytes(uint64_t val) {
    if (val < 0x8000u)      return 2u;
    if (val <= 0xFFFFu)     return 4u;
    if (val <= 0xFFFFFFFFu) return 6u;
    return 10u;
}

static void emit_cv_numeric_leaf(FILE *out, uint64_t val) {
    if (val < 0x8000u) {
        fprintf(out, "\t.short %u\n", (unsigned)val);
    } else if (val <= 0xFFFFu) {
        fprintf(out, "\t.short 0x8002, %u\n", (unsigned)val); /* LF_USHORT */
    } else if (val <= 0xFFFFFFFFu) {
        fprintf(out, "\t.short 0x8004\n\t.long %" PRIu32 "\n", (uint32_t)val); /* LF_ULONG */
    } else {
        fprintf(out, "\t.short 0x800A\n\t.quad %" PRIu64 "\n", val); /* LF_UQUADWORD */
    }
}

static void emit_cv_pad4(FILE *out, size_t nbytes) {
    size_t rem = (4u - (nbytes & 3u)) & 3u;
    for (size_t k = rem; k > 0u; --k) {
        fprintf(out, "\t.byte 0x%02x\n", (unsigned)(0xF0u + k));
    }
}

static void emit_codeview_debug_info(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                     const PirResolvedVarLoc *var_locs, uint32_t var_locs_len) {
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t *cv_tidx = (uint32_t *)calloc(mod->dbg_recs.len + 1u, sizeof(uint32_t));
    if (!cv_tidx) abort();
    uint32_t next_ti = 0x1000u;

    /* Pass 1: assign built-in and .debug$T CodeView type indices. */
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        if (r->kind == PIR_DBG_BASE) {
            cv_tidx[i] = cv_builtin_type(r);
        } else if (r->kind == PIR_DBG_DERIVED || r->kind == PIR_DBG_COMPOSITE || r->kind == PIR_DBG_ENUM) {
            cv_tidx[i] = next_ti++;
        } else if (r->kind == PIR_DBG_FUNC_TYPE) {
            next_ti++; /* LF_ARGLIST at next_ti - 1, LF_PROCEDURE at next_ti */
            cv_tidx[i] = next_ti++;
        } else {
            cv_tidx[i] = 0x0003u;
        }
    }

    /* Emit .debug$T (CodeView C13 type stream). */
    fprintf(out, "\t.section .debug$T,\"rn\"\n");
    fprintf(out, "\t.p2align 2\n");
    fprintf(out, "\t.long 4\n"); /* CV_SIGNATURE_C13 */
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        if (r->kind == PIR_DBG_DERIVED) {
            uint32_t bti = (r->u.derived.base < mod->dbg_recs.len) ? cv_tidx[r->u.derived.base] : 0x0003u;
            if (r->u.derived.dkind == PIR_DBG_DER_PTR || r->u.derived.dkind == PIR_DBG_DER_REF) {
                /* LF_POINTER (0x1002): len=10, leaf, referent(4), attrs(4) (64-bit near ptr=0x0001000C) */
                fprintf(out, "\t.short 10, 0x1002\n\t.long 0x%08x, 0x0001000C\n", bti);
            } else {
                /* LF_MODIFIER (0x1001): len=10, leaf, referent(4), mods(2), pad(2) */
                uint16_t modf = (r->u.derived.dkind == PIR_DBG_DER_CONST) ? 1u
                              : (r->u.derived.dkind == PIR_DBG_DER_VOLATILE) ? 2u : 0u;
                fprintf(out, "\t.short 10, 0x1001\n\t.long 0x%08x\n\t.short %u\n\t.byte 0xF2, 0xF1\n",
                        bti, (unsigned)modf);
            }
        } else if (r->kind == PIR_DBG_COMPOSITE) {
            const char *nm = r->u.composite.name ? r->u.composite.name : "";
            size_t nlen = strlen(nm) + 1u;
            size_t nsz  = cv_numeric_leaf_bytes(r->u.composite.bytes);
            uint16_t leaf = (r->u.composite.ckind == PIR_DBG_COMP_UNION) ? 0x1506u : 0x1505u;
            size_t raw = (leaf == 0x1506u) ? (12u + nsz + nlen) : (20u + nsz + nlen);
            size_t padded = (raw + 3u) & ~(size_t)3u;
            fprintf(out, "\t.short %u, 0x%04x\n", (unsigned)(padded - 2u), (unsigned)leaf);
            if (leaf == 0x1506u) {
                fprintf(out, "\t.short 0, 0x0080\n\t.long 0\n");
            } else {
                fprintf(out, "\t.short 0, 0x0080\n\t.long 0, 0, 0\n");
            }
            emit_cv_numeric_leaf(out, r->u.composite.bytes);
            fputs("\t.asciz ", out); pir_asm_emit_escaped_cstr(out, nm); fputc('\n', out);
            emit_cv_pad4(out, raw);
        } else if (r->kind == PIR_DBG_ENUM) {
            const char *nm = r->u.en.name ? r->u.en.name : "";
            size_t nlen = strlen(nm) + 1u;
            uint32_t bti = (r->u.en.base < mod->dbg_recs.len) ? cv_tidx[r->u.en.base] : 0x0074u;
            size_t raw = 16u + nlen;
            size_t padded = (raw + 3u) & ~(size_t)3u;
            fprintf(out, "\t.short %u, 0x1507\n\t.short 0, 0x0080\n\t.long 0x%08x, 0\n",
                    (unsigned)(padded - 2u), bti);
            fputs("\t.asciz ", out); pir_asm_emit_escaped_cstr(out, nm); fputc('\n', out);
            emit_cv_pad4(out, raw);
        } else if (r->kind == PIR_DBG_FUNC_TYPE) {
            uint32_t al_ti = cv_tidx[i] - 1u;
            uint32_t np = r->u.func_type.param_count;
            fprintf(out, "\t.short %u, 0x1201\n\t.long %u\n", (unsigned)(6u + np * 4u), np);
            for (uint32_t p = 0u; p < np; ++p) {
                uint32_t pti = (r->u.func_type.params[p] < mod->dbg_recs.len) ? cv_tidx[r->u.func_type.params[p]] : 0x0074u;
                fprintf(out, "\t.long 0x%08x\n", pti);
            }
            uint32_t rti = (r->u.func_type.ret != PIR_INVALID_ID && r->u.func_type.ret < mod->dbg_recs.len)
                               ? cv_tidx[r->u.func_type.ret] : 0x0003u;
            /* LF_PROCEDURE (0x1008): len=14, leaf, rvtype(4), calltype(1), funcattr(1), cparm(2), arglist(4) */
            fprintf(out, "\t.short 14, 0x1008\n\t.long 0x%08x\n\t.byte 0, 0\n\t.short %u\n\t.long 0x%08x\n",
                    rti, (unsigned)np, al_ti);
        }
    }

    /* Emit .debug$S (CodeView C13 symbol stream). */
    fprintf(out, "\t.section .debug$S,\"rn\"\n");
    fprintf(out, "\t.p2align 2\n");
    fprintf(out, "\t.long 4\n"); /* CV_SIGNATURE_C13 */
    fprintf(out, "\t.long 0xF1\n"); /* DEBUG_S_SYMBOLS */
    fprintf(out, "\t.long %scv_syms_end - %scv_syms_start\n", lp, lp);
    fprintf(out, "%scv_syms_start:\n", lp);
    /* S_COMPILE3 (0x113C) */
    const PirDbgRec *cu = NULL;
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        if (mod->dbg_recs.data[i].kind == PIR_DBG_CU) { cu = &mod->dbg_recs.data[i]; break; }
    }
    const char *prod = (cu && cu->u.cu.producer) ? cu->u.cu.producer : "pirc 1.0";
    size_t plen = strlen(prod) + 1u;
    size_t c3_raw = 32u + plen;
    size_t c3_pad = (c3_raw + 3u) & ~(size_t)3u;
    fprintf(out, "\t.short %u, 0x113C\n\t.long 0\n\t.short 0x00D0\n\t.short 1,0,0,0, 1,0,0,0\n",
            (unsigned)(c3_pad - 2u));
    fputs("\t.asciz ", out); pir_asm_emit_escaped_cstr(out, prod); fputc('\n', out);
    emit_cv_pad4(out, c3_raw);

    /* Pre-bucket PIR_DBG_VAR records by enclosing PIR_DBG_FUNC in O(N_dbg_recs) ascending order. */
    uint32_t nrecs = mod->dbg_recs.len;
    uint32_t *fn_first_var = nrecs ? (uint32_t *)malloc((size_t)nrecs * sizeof(uint32_t)) : NULL;
    uint32_t *var_next     = nrecs ? (uint32_t *)malloc((size_t)nrecs * sizeof(uint32_t)) : NULL;
    if (nrecs && (!fn_first_var || !var_next)) abort();
    for (uint32_t i = 0u; i < nrecs; ++i) {
        fn_first_var[i] = PIR_INVALID_ID;
        var_next[i]     = PIR_INVALID_ID;
    }
    for (uint32_t vi = nrecs; vi-- > 0u; ) {
        const PirDbgRec *vr = &mod->dbg_recs.data[vi];
        if (vr->kind != PIR_DBG_VAR) continue;
        PirDbgId sc = vr->u.var.scope;
        for (uint32_t depth = 0u; depth < 32u && sc != PIR_INVALID_ID && sc < nrecs; ++depth) {
            const PirDbgRec *sr = &mod->dbg_recs.data[sc];
            if (sr->kind == PIR_DBG_FUNC) {
                var_next[vi]     = fn_first_var[sc];
                fn_first_var[sc] = vi;
                break;
            }
            if (sr->kind != PIR_DBG_SCOPE) break;
            sc = sr->u.scope.parent;
        }
    }

    /* Per-function S_GPROC32 (0x1110) + S_LOCAL (0x113E) + S_END (0x0006) */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (!f->is_defined || f->naked_asm != NULL) continue;
        const PirDbgRec *fr = (f->dbg_id != PIR_INVALID_ID && f->dbg_id < nrecs)
                                  ? &mod->dbg_recs.data[f->dbg_id] : NULL;
        const char *fnm = (fr && fr->u.func.name) ? fr->u.func.name : f->name;
        uint32_t fti = (fr && fr->u.func.type_id < nrecs) ? cv_tidx[fr->u.func.type_id] : 0u;
        size_t flen = strlen(fnm) + 1u;
        size_t gp_raw = 39u + flen;
        size_t gp_pad = (gp_raw + 3u) & ~(size_t)3u;
        fprintf(out, "\t.short %u, 0x1110\n", (unsigned)(gp_pad - 2u));
        fprintf(out, "\t.long 0, 0, 0\n"); /* parent, end, next */
        fprintf(out, "\t.long %sfunc_end%u - %sfunc_begin%u\n", lp, fi, lp, fi);
        fprintf(out, "\t.long 0, 0\n"); /* dbgstart, dbgend */
        fprintf(out, "\t.long 0x%08x\n", fti);
        fprintf(out, "\t.secrel32 %sfunc_begin%u\n\t.secidx %sfunc_begin%u\n\t.byte 0\n", lp, fi, lp, fi);
        fputs("\t.asciz ", out); pir_asm_emit_escaped_cstr(out, fnm); fputc('\n', out);
        emit_cv_pad4(out, gp_raw);

        if (fr && fn_first_var) {
            for (uint32_t vi = fn_first_var[f->dbg_id]; vi != PIR_INVALID_ID; vi = var_next[vi]) {
                const PirDbgRec *vr = &mod->dbg_recs.data[vi];
                const char *vnm = vr->u.var.name ? vr->u.var.name : "";
                uint32_t vti = (vr->u.var.type_id < nrecs) ? cv_tidx[vr->u.var.type_id] : 0x0074u;
                size_t vlen = strlen(vnm) + 1u;
                size_t loc_raw = 10u + vlen;
                size_t loc_pad = (loc_raw + 3u) & ~(size_t)3u;
                fprintf(out, "\t.short %u, 0x113E\n\t.long 0x%08x\n\t.short %u\n",
                        (unsigned)(loc_pad - 2u), vti, vr->u.var.arg > 0u ? 1u : 0u);
                fputs("\t.asciz ", out); pir_asm_emit_escaped_cstr(out, vnm); fputc('\n', out);
                emit_cv_pad4(out, loc_raw);
                if (var_locs && vi < var_locs_len) {
                    if (var_locs[vi].cv_kind == PIR_CV_LOC_FP_REL) {
                        if (var_locs[vi].cv_large_func) {
                            /* S_DEFRANGE_FRAMEPOINTER_REL_FULL_SCOPE (0x1144): no 16-bit cbRange limit */
                            fprintf(out, "\t.short 6, 0x1144\n");
                            fprintf(out, "\t.long %" PRId32 "\n", var_locs[vi].cv_fp_off);
                        } else {
                            /* S_DEFRANGE_FRAMEPOINTER_REL (0x1142) */
                            fprintf(out, "\t.short 14, 0x1142\n");
                            fprintf(out, "\t.long %" PRId32 "\n", var_locs[vi].cv_fp_off);
                            fprintf(out, "\t.secrel32 %sfunc_begin%u\n\t.secidx %sfunc_begin%u\n", lp, fi, lp, fi);
                            fprintf(out, "\t.short %sfunc_end%u - %sfunc_begin%u\n", lp, fi, lp, fi);
                        }
                    } else if (var_locs[vi].cv_kind == PIR_CV_LOC_REG) {
                        /* S_DEFRANGE_REGISTER (0x1141) */
                        fprintf(out, "\t.short 14, 0x1141\n");
                        fprintf(out, "\t.short %u, 0\n", (unsigned)var_locs[vi].cv_reg);
                        fprintf(out, "\t.secrel32 %sfunc_begin%u\n\t.secidx %sfunc_begin%u\n", lp, fi, lp, fi);
                        if (var_locs[vi].cv_large_func) {
                            /* Clamp cbRange to CV MaxDefRange (0xF000) to avoid 16-bit overflow. */
                            fprintf(out, "\t.short 0xF000\n");
                        } else {
                            fprintf(out, "\t.short %sfunc_end%u - %sfunc_begin%u\n", lp, fi, lp, fi);
                        }
                    }
                }
            }
        }
        /* S_END (0x0006) */
        fprintf(out, "\t.short 2, 0x0006\n");
    }
    fprintf(out, "%scv_syms_end:\n", lp);
    fprintf(out, "\t.p2align 2\n");
    free(fn_first_var);
    free(var_next);
    free(cv_tidx);
}

static bool pir_asm_emit_module_footer_ex(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                          const PirResolvedVarLoc *var_locs, uint32_t var_locs_len,
                                          PirAsmNeedsQuoteFn needs_quote) {
    PirObjFormat fmt = pir_asm_obj_format(target);

    if (fmt == PIR_OBJ_COFF) {
        if (mod->dbg_recs.len > 0u) {
            emit_codeview_debug_info(out, mod, target, var_locs, var_locs_len);
        }
        return true;
    }

    if (mod->dbg_recs.len > 0u || (mod->files.len > 0u && fmt == PIR_OBJ_MACHO)) {
        emit_dwarf_debug_info(out, mod, target, var_locs, var_locs_len, needs_quote);
    }

    if (fmt == PIR_OBJ_MACHO) {
        fprintf(out, ".subsections_via_symbols\n");
    } else {
        fprintf(out, "\t.section .note.GNU-stack,\"\",%sprogbits\n", pir_asm_elf_type_pfx(target));
    }
    return true;
}

bool pir_asm_emit_module_footer(FILE *out, const PirModule *mod, const PirTargetSpec *target) {
    return pir_asm_emit_module_footer_ex(out, mod, target, NULL, 0u, NULL);
}

void pir_asm_unexpected_op(const char *arch_name, MOpcode op) {
    fprintf(stderr, "pirc internal error: unexpected MIR opcode %u in %s asm emitter\n",
            (unsigned)op, arch_name);
    abort();
}

void pir_asm_std_emitter_setup(PirCodeEmitter *em, PirAsmBaseCtx *base,
                               FILE *out, const PirTargetSpec *target,
                               PirAsmNeedsQuoteFn needs_quote,
                               bool (*emit_func)(PirCodeEmitter *, const PirModule *, const MFunc *)) {
    base->out         = out;
    base->target      = target;
    base->needs_quote = needs_quote;
    em->ctx                = base;
    em->emit_module_header = pir_asm_std_emit_header;
    em->emit_function      = emit_func;
    em->emit_globals       = pir_asm_std_emit_globals;
    em->emit_module_footer = pir_asm_std_emit_footer;
}

bool pir_asm_std_emit_header(PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target) {
    PirAsmBaseCtx *ctx = (PirAsmBaseCtx *)em->ctx;
    if (ctx->header_prefix) fputs(ctx->header_prefix, ctx->out);
    if (ctx->header_emit_text_sec) {
        pir_asm_emit_section_directive(ctx->out, mod, target, NULL, PIR_GSEG_RODATA, false, false, true);
    }
    if (ctx->header_suffix) fputs(ctx->header_suffix, ctx->out);
    if (mod->files.len > 0u && mod->dbg_recs.len > 0u &&
        pir_asm_obj_format(target) != PIR_OBJ_COFF &&
        (target->arch == PIR_ARCH_ARM64 || target->arch == PIR_ARCH_X86_64 || target->arch == PIR_ARCH_RV64)) {
        const PirDbgRec *cu_rec = NULL;
        for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
            if (mod->dbg_recs.data[i].kind == PIR_DBG_CU) { cu_rec = &mod->dbg_recs.data[i]; break; }
        }
        fputs("\t.file 0 ", ctx->out);
        pir_asm_emit_escaped_cstr(ctx->out, (cu_rec && cu_rec->u.cu.dir) ? cu_rec->u.cu.dir : ".");
        fputs(" \"<cu>\"\n", ctx->out);
    }
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

bool pir_asm_std_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    PirAsmBaseCtx *ctx = (PirAsmBaseCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, ctx->needs_quote);
}

bool pir_asm_std_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target) {
    PirAsmBaseCtx *ctx = (PirAsmBaseCtx *)em->ctx;
    return pir_asm_emit_module_footer_ex(ctx->out, mod, target, ctx->var_locs, ctx->var_locs_len,
                                         ctx->needs_quote);
}

void pir_asm_emit_blocks_tracked(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                                 const MFunc *mf, const uint32_t *blk_redir, const bool *blk_skip,
                                 MOpcode jmp_op, bool use_bb_label,
                                 PirAsmEmitInstFn emit_inst, void *ctx, uint32_t *cur_blk_out) {
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;
    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        if (cur_blk_out) *cur_blk_out = b;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) {
            if (use_bb_label) {
                fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);
            } else {
                fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
            }
        }
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (jmp_op != MI_NOP && ins->op == jmp_op && j + 1u == blk->insts.len &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK) {
                uint32_t bid = ins->ops[0].u.block_id;
                uint32_t tgt = (blk_redir && bid < nb) ? blk_redir[bid] : bid;
                if (tgt == next_live) continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
        }
    }
}

void pir_asm_emit_blocks(FILE *out, const PirModule *mod, const PirTargetSpec *target,
                         const MFunc *mf, const uint32_t *blk_redir, const bool *blk_skip,
                         MOpcode jmp_op, bool use_bb_label,
                         PirAsmEmitInstFn emit_inst, void *ctx) {
    pir_asm_emit_blocks_tracked(out, mod, target, mf, blk_redir, blk_skip,
                                jmp_op, use_bb_label, emit_inst, ctx, NULL);
}

static uint32_t const_pool_hash(uint64_t bits, uint8_t width) {
    uint64_t x = bits ^ ((uint64_t)width * UINT64_C(0x9E3779B97F4A7C15));
    x ^= x >> 30u;
    x *= UINT64_C(0xBF58476D1CE4E5B9);
    x ^= x >> 27u;
    x *= UINT64_C(0x94D049BB133111EB);
    x ^= x >> 31u;
    return (uint32_t)x;
}

static void const_pool_rebuild_htab(PirConstPool *pool) {
    uint32_t need = 64u;
    while (need < pool->len * 2u + 16u) need <<= 1u;
    if (need > pool->htab_cap) {
        uint32_t *nh = (uint32_t *)realloc(pool->htab, (size_t)need * sizeof(uint32_t));
        if (!nh) abort();
        pool->htab     = nh;
        pool->htab_cap = need;
    }
    memset(pool->htab, 0, (size_t)pool->htab_cap * sizeof(uint32_t));
    uint32_t mask = pool->htab_cap - 1u;
    for (uint32_t i = 0u; i < pool->len; ++i) {
        uint32_t pos = const_pool_hash(pool->data[i].bits, pool->data[i].width) & mask;
        while (pool->htab[pos] != 0u) pos = (pos + 1u) & mask;
        pool->htab[pos] = i + 1u;
    }
    pool->htab_len = pool->len;
}

static uint32_t const_pool_push(PirConstPool *pool, uint64_t bits, uint8_t width) {
    if (pool->len >= pool->cap) {
        uint32_t ncap = pool->cap ? (pool->cap * 2u) : 16u;
        PirConstEntry *nd = (PirConstEntry *)realloc(pool->data,
                                                     (size_t)ncap * sizeof(PirConstEntry));
        if (!nd) abort();
        pool->data = nd;
        pool->cap  = ncap;
    }
    uint32_t id = pool->len++;
    pool->data[id].bits  = bits;
    pool->data[id].width = width;
    return id;
}

uint32_t pir_const_pool_add(PirConstPool *pool, uint64_t bits, uint8_t width) {
    if (pool->len < pool->htab_len) {
        /* Caller reset or truncated pool->len directly (e.g. pool->len = 0 between functions). */
        pool->htab_len = 0u;
    }
    if (pool->len > 16u) {
        if (pool->htab_len != pool->len || pool->htab_cap == 0u ||
            (pool->len + 1u) * 2u >= pool->htab_cap) {
            const_pool_rebuild_htab(pool);
        }
        uint32_t mask = pool->htab_cap - 1u;
        uint32_t pos  = const_pool_hash(bits, width) & mask;
        while (pool->htab[pos] != 0u) {
            uint32_t idx = pool->htab[pos] - 1u;
            if (pool->data[idx].bits == bits && pool->data[idx].width == width) {
                return idx;
            }
            pos = (pos + 1u) & mask;
        }
        uint32_t id = const_pool_push(pool, bits, width);
        pool->htab[pos] = id + 1u;
        pool->htab_len  = pool->len;
        return id;
    }
    for (uint32_t i = 0u; i < pool->len; ++i) {
        if (pool->data[i].bits == bits && pool->data[i].width == width) {
            return i;
        }
    }
    return const_pool_push(pool, bits, width);
}

void pir_const_pool_free(PirConstPool *pool) {
    free(pool->data);
    free(pool->htab);
    pool->data     = NULL;
    pool->len      = 0u;
    pool->cap      = 0u;
    pool->htab     = NULL;
    pool->htab_cap = 0u;
    pool->htab_len = 0u;
}

void pir_asm_emit_const_pool(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                             const PirConstPool *pool, const char *lbl_tag, const char *dir64) {
    if (pool->len == 0u) return;
    const char *lp = pir_asm_lbl_pfx(target);
    fputs("\t.section .rodata\n", out);
    for (uint32_t i = 0u; i < pool->len; ++i) {
        const PirConstEntry *e = &pool->data[i];
        if (e->width == 4u) {
            fprintf(out, "\t.p2align 2\n%s%s%u_%u:\n\t.long 0x%08" PRIx32 "\n",
                    lp, lbl_tag, fn_index, i, (uint32_t)(e->bits & 0xFFFFFFFFu));
        } else if (!dir64) {
            uint32_t w0 = target->is_big_endian ? (uint32_t)(e->bits >> 32u)
                                                : (uint32_t)(e->bits & 0xFFFFFFFFu);
            uint32_t w1 = target->is_big_endian ? (uint32_t)(e->bits & 0xFFFFFFFFu)
                                                : (uint32_t)(e->bits >> 32u);
            fprintf(out, "\t.p2align 3\n%s%s%u_%u:\n\t.long 0x%08" PRIx32 ", 0x%08" PRIx32 "\n",
                    lp, lbl_tag, fn_index, i, w0, w1);
        } else {
            fprintf(out, "\t.p2align 3\n%s%s%u_%u:\n\t%s 0x%" PRIx64 "\n",
                    lp, lbl_tag, fn_index, i, dir64, e->bits);
        }
    }
    fputc('\n', out);
}

/* =========================================================================
 * Table-Driven Top-Level Backend Driver
 * ========================================================================= */

typedef struct {
    PirArch arch;
    bool (*isel_func)(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                      const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
    bool (*frame_lower)(MFunc *mf, PirDiag *diag);
    void (*asm_emitter_init)(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
    void (*obj_emitter_init)(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);
} PirBackendDesc;

static const PirBackendDesc PIR_BACKENDS[] = {
    { PIR_ARCH_ARM64,       pir_arm64_isel_func,   pir_arm64_frame_lower,   pir_arm64_asm_emitter_init,       pir_arm64_obj_emitter_init       },
    { PIR_ARCH_X86_64,      pir_x64_isel_func,     pir_x64_frame_lower,     pir_x64_asm_emitter_init,         pir_x64_obj_emitter_init         },
    { PIR_ARCH_I386,        pir_i386_isel_func,    pir_i386_frame_lower,    pir_i386_asm_emitter_init,        pir_i386_obj_emitter_init        },
    { PIR_ARCH_RV32,        pir_rv32_isel_func,    pir_rv32_frame_lower,    pir_rv32_asm_emitter_init,        pir_rv32_obj_emitter_init        },
    { PIR_ARCH_RV32EC,      pir_rv32_isel_func,    pir_rv32_frame_lower,    pir_rv32_asm_emitter_init,        pir_rv32_obj_emitter_init        },
    { PIR_ARCH_RV64,        pir_rv64_isel_func,    pir_rv64_frame_lower,    pir_rv64_asm_emitter_init,        pir_rv64_obj_emitter_init        },
    { PIR_ARCH_LOONGARCH64, pir_rv64_isel_func,    pir_rv64_frame_lower,    pir_loongarch64_asm_emitter_init, pir_loongarch64_obj_emitter_init },
    { PIR_ARCH_PPC32,       pir_ppc32_isel_func,   pir_ppc32_frame_lower,   pir_ppc32_asm_emitter_init,       pir_ppc32_obj_emitter_init       },
    { PIR_ARCH_PPC64,       pir_ppc64_isel_func,   pir_ppc64_frame_lower,   pir_ppc64_asm_emitter_init,       pir_ppc64_obj_emitter_init       },
    { PIR_ARCH_AVR,         pir_avr_isel_func,     pir_avr_frame_lower,     pir_avr_asm_emitter_init,         pir_avr_obj_emitter_init         },
    { PIR_ARCH_MSP430,      pir_msp430_isel_func,  pir_msp430_frame_lower,  pir_msp430_asm_emitter_init,      pir_msp430_obj_emitter_init      },
    { PIR_ARCH_M68K,        pir_m68k_isel_func,    pir_m68k_frame_lower,    pir_m68k_asm_emitter_init,        pir_m68k_obj_emitter_init        },
    { PIR_ARCH_SPARC32,     pir_sparc32_isel_func, pir_sparc32_frame_lower, pir_sparc32_asm_emitter_init,     pir_sparc32_obj_emitter_init     },
    { PIR_ARCH_SPARC64,     pir_sparc64_isel_func, pir_sparc64_frame_lower, pir_sparc64_asm_emitter_init,     pir_sparc64_obj_emitter_init     },
    { PIR_ARCH_MIPS32,      pir_mips32_isel_func,  pir_mips32_frame_lower,  pir_mips32_asm_emitter_init,      pir_mips32_obj_emitter_init      },
    { PIR_ARCH_MIPS64,      pir_mips64_isel_func,  pir_mips64_frame_lower,  pir_mips64_asm_emitter_init,      pir_mips64_obj_emitter_init      },
    { PIR_ARCH_S390X,       pir_s390x_isel_func,   pir_s390x_frame_lower,   pir_s390x_asm_emitter_init,       pir_s390x_obj_emitter_init       },
    { PIR_ARCH_THUMB2,      pir_thumb2_isel_func,  pir_thumb2_frame_lower,  pir_thumb2_asm_emitter_init,      pir_thumb2_obj_emitter_init      },
    { PIR_ARCH_THUMB1,      pir_thumb2_isel_func,  pir_thumb2_frame_lower,  pir_thumb1_asm_emitter_init,      pir_thumb1_obj_emitter_init      },
    { PIR_ARCH_ARM32,       pir_thumb2_isel_func,  pir_thumb2_frame_lower,  pir_arm32_asm_emitter_init,       pir_arm32_obj_emitter_init       },
    { PIR_ARCH_XTENSA,      pir_xtensa_isel_func,  pir_xtensa_frame_lower,  pir_xtensa_asm_emitter_init,      pir_xtensa_obj_emitter_init      },
    { PIR_ARCH_PIC18,       pir_pic_isel_func,     pir_pic_frame_lower,     pir_pic18_asm_emitter_init,       pir_pic18_obj_emitter_init       },
    { PIR_ARCH_PIC16,       pir_pic_isel_func,     pir_pic_frame_lower,     pir_pic16_asm_emitter_init,       pir_pic16_obj_emitter_init       },
    { PIR_ARCH_I8051,       pir_i8051_isel_func,   pir_i8051_frame_lower,   pir_i8051_asm_emitter_init,       pir_i8051_obj_emitter_init       },
    { PIR_ARCH_Z80,         pir_z80_isel_func,     pir_z80_frame_lower,     pir_z80_asm_emitter_init,         pir_z80_obj_emitter_init         },
    { PIR_ARCH_STM8,        pir_stm8_isel_func,    pir_stm8_frame_lower,    pir_stm8_asm_emitter_init,        pir_stm8_obj_emitter_init        },
    { PIR_ARCH_MOS6502,     pir_mos65_isel_func,   pir_mos65_frame_lower,   pir_mos6502_asm_emitter_init,     pir_mos6502_obj_emitter_init     },
    { PIR_ARCH_MOS65C02,    pir_mos65_isel_func,   pir_mos65_frame_lower,   pir_mos6502_asm_emitter_init,     pir_mos6502_obj_emitter_init     },
    { PIR_ARCH_MOS65816,    pir_mos65_isel_func,   pir_mos65_frame_lower,   pir_mos65816_asm_emitter_init,    pir_mos65816_obj_emitter_init    },
    { PIR_ARCH_I8086,       pir_i8086_isel_func,   pir_i8086_frame_lower,   pir_i8086_asm_emitter_init,       pir_i8086_obj_emitter_init       },
    { PIR_ARCH_PIC24,       pir_pic24_isel_func,   pir_pic24_frame_lower,   pir_pic24_asm_emitter_init,       pir_pic24_obj_emitter_init       },
};

static const PirBackendDesc *find_backend_desc(PirArch arch) {
    for (size_t i = 0u; i < sizeof(PIR_BACKENDS) / sizeof(PIR_BACKENDS[0]); ++i) {
        if (PIR_BACKENDS[i].arch == arch) return &PIR_BACKENDS[i];
    }
    return NULL;
}

static bool pir_name_is_returns_twice_sym(const char *s) {
    if (!s) return false;
    if (pir_is_returns_twice_name(s) || strcmp(s, "qsetjmp") == 0) return true;
    if (pir_sym_is_raw(s)) {
        const char *r = s + 1;
        if (pir_is_returns_twice_name(r) || strcmp(r, "qsetjmp") == 0) return true;
    }
    return false;
}

bool pir_sym_is_returns_twice(const PirModule *mod, const char *name) {
    if (!name) return false;
    if (pir_name_is_returns_twice_sym(name)) return true;
    if (!mod) return false;

    const char *raw_name = pir_sym_is_raw(name) ? (name + 1) : name;
    const char *canon = name;
    for (uint32_t step = 0u; step < mod->aliases.len; ++step) {
        bool found = false;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            const PirAlias *al = &mod->aliases.data[i];
            if (al->name && al->target && strcmp(al->name, canon) == 0) {
                canon = al->target;
                found = true;
                break;
            }
        }
        if (!found) break;
    }
    if (canon != name && pir_name_is_returns_twice_sym(canon)) return true;

    const char *canon_raw = pir_sym_is_raw(canon) ? (canon + 1) : canon;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (!f->name || (f->attrs & PIR_FATTR_RETURNS_TWICE) == 0u) continue;
        const char *f_raw = pir_sym_is_raw(f->name) ? (f->name + 1) : f->name;
        if (strcmp(f->name, name) == 0 || strcmp(f->name, canon) == 0 ||
            strcmp(f_raw, raw_name) == 0 || strcmp(f_raw, canon_raw) == 0) {
            return true;
        }
    }
    return false;
}

static bool pir_backend_lower_function(const PirBackendDesc *bd, const PirModule *mod,
                                       const PirFunction *fn, uint32_t fi,
                                       const PirTargetSpec *target, PirAsmBaseCtx *dbg_ctx,
                                       MFunc *out_mf, PirDiag *diag) {
    bool ok = bd->isel_func(mod, fn, fi, target, out_mf, diag);
    if (ok) {
        out_mf->pir_mod = mod;
        out_mf->has_returns_twice_call = pir_fn_has_returns_twice(mod, fn);
    }
#ifdef PIR_VERIFY_ALL
    if (ok) ok = pir_mir_verify_pre_ra(out_mf, diag);
#endif
    if (ok) ok = pir_regalloc_run(out_mf, diag);
#ifdef PIR_VERIFY_ALL
    if (ok) ok = pir_mir_verify_post_ra(out_mf, diag);
#endif
    if (ok) ok = bd->frame_lower(out_mf, diag);
    if (ok && dbg_ctx && dbg_ctx->var_locs && out_mf->dbg_vars.len > 0u) {
        pir_asm_resolve_func_dbg_vars(dbg_ctx, mod, target, out_mf);
    }
    if (ok) pir_sched_run(out_mf);
    return ok;
}

bool pir_backend_emit_asm(const PirModule *mod, const PirTargetSpec *target,
                          FILE *out, PirDiag *diag) {
    elf_sec_cache_reset();
    const PirBackendDesc *bd = find_backend_desc(target->arch);
    if (!bd) {
        pir_diag_error(diag, 0u, 0u,
                       "native assembly emission for target '%s' is not supported",
                       target->triple);
        return false;
    }

    PirCodeEmitter em;
    bd->asm_emitter_init(&em, out, target);

    PirAsmBaseCtx *base_ctx = (PirAsmBaseCtx *)em.ctx;
    if (base_ctx && mod->dbg_recs.len > 0u) {
        base_ctx->var_locs = (PirResolvedVarLoc *)calloc(mod->dbg_recs.len, sizeof(PirResolvedVarLoc));
        if (!base_ctx->var_locs) abort();
        base_ctx->var_locs_len = mod->dbg_recs.len;
    }

    bool ok = em.emit_module_header(&em, mod, target);

    for (uint32_t fi = 0u; fi < mod->funcs.len && ok; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        if (fn->naked_asm != NULL) {
            PirAsmBaseCtx *bctx = (PirAsmBaseCtx *)em.ctx;
            PirAsmNeedsQuoteFn nq = bctx ? bctx->needs_quote : NULL;
            pir_asm_emit_section_directive(out, mod, target, fn->section, PIR_GSEG_RODATA, false, false, true);
            pir_asm_emit_linkage(out, target, fn->linkage, fn->name, nq);
            if (pir_asm_obj_format(target) == PIR_OBJ_ELF) {
                fputs("\t.type ", out);
                pir_asm_emit_sym(out, target, fn->name, NULL, nq);
                fprintf(out, ", %sfunction\n", pir_asm_elf_type_pfx(target));
            }
            fputs("\t.p2align 2\n", out);
            pir_asm_emit_sym(out, target, fn->name, NULL, nq);
            fputs(":\n", out);
            fputs(fn->naked_asm, out);
            fputc('\n', out);
            if (pir_asm_obj_format(target) == PIR_OBJ_ELF) {
                fputs("\t.size ", out);
                pir_asm_emit_sym(out, target, fn->name, NULL, nq);
                fputs(", .-", out);
                pir_asm_emit_sym(out, target, fn->name, NULL, nq);
                fputc('\n', out);
            }
            fputc('\n', out);
            continue;
        }

        MFunc mf;
        ok = pir_backend_lower_function(bd, mod, fn, fi, target, base_ctx, &mf, diag);
        if (ok) ok = em.emit_function(&em, mod, &mf);
        mfunc_destroy(&mf);
    }

    if (ok) ok = em.emit_globals(&em, mod, target);
    if (em.emit_module_footer) {
        bool footer_ok = em.emit_module_footer(&em, mod, target);
        if (ok) ok = footer_ok;
    }

    if (base_ctx && em.ctx) {
        free(base_ctx->var_locs);
        base_ctx->var_locs     = NULL;
        base_ctx->var_locs_len = 0u;
    }
    free(em.ctx);
    return ok;
}

bool pir_backend_can_emit_obj_direct(const PirModule *mod, const PirTargetSpec *target) {
    if (!mod || !target) return false;
    const PirBackendDesc *bd = find_backend_desc(target->arch);
    if (!bd || !bd->obj_emitter_init) return false;
    if (mod->module_asms.len > 0u) return false;
    if (mod->files.len > 0u || mod->dbg_recs.len > 0u) return false;
    if (target->caps.unwind_model == PIR_UNWIND_TABLE) return false;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->naked_asm != NULL) return false;
    }
    return true;
}

bool pir_backend_emit_obj(const PirModule *mod, const PirTargetSpec *target,
                          const char *output_path, PirDiag *diag) {
    const PirBackendDesc *bd = find_backend_desc(target->arch);
    if (!bd || !bd->obj_emitter_init) {
        pir_diag_error(diag, 0u, 0u,
                       "direct object emission for target '%s' is not supported",
                       target->triple);
        return false;
    }

    PirObj obj;
    pir_obj_init(&obj, target);

    PirCodeEmitter em;
    bd->obj_emitter_init(&em, &obj, target);

    bool ok = em.emit_module_header(&em, mod, target);

    for (uint32_t fi = 0u; fi < mod->funcs.len && ok; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        MFunc mf;
        ok = pir_backend_lower_function(bd, mod, fn, fi, target, NULL, &mf, diag);
        if (ok) ok = em.emit_function(&em, mod, &mf);
        mfunc_destroy(&mf);
    }

    if (ok) ok = em.emit_globals(&em, mod, target);
    if (em.emit_module_footer) {
        bool footer_ok = em.emit_module_footer(&em, mod, target);
        if (ok) ok = footer_ok;
    }
    if (ok) {
        ok = pir_obj_write(&obj, target, output_path);
        if (!ok) {
            pir_diag_error(diag, 0u, 0u, "failed to write object file '%s'", output_path);
        }
    }

    free(em.ctx);
    pir_obj_destroy(&obj);
    return ok;
}

/* =========================================================================
 * Shared Symbol Matching & Sibling-ISA Assembly Helpers
 * ========================================================================= */

static bool pir_asm_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

bool pir_asm_name_in_list(const char *s, const char *const *list, size_t n, bool ci) {
    for (size_t i = 0u; i < n; ++i) {
        if (ci ? pir_asm_strcasecmp(s, list[i]) : (strcmp(s, list[i]) == 0)) return true;
    }
    return false;
}

bool pir_asm_is_bare_ident(const char *s, bool allow_leading_dot, bool allow_dollar) {
    if (!s || !s[0]) return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_' ||
          (allow_leading_dot && c0 == '.'))) {
        return false;
    }
    for (const char *p = s + 1; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' ||
              (allow_dollar && c == '$'))) {
            return false;
        }
    }
    return true;
}

bool pir_asm_quote_leading_dot(const char *name) {
    return name && name[0] == '.';
}

static bool match_reg_num_range(const char *s, uint32_t max_val) {
    if (s[0] < '0' || s[0] > '9') return false;
    if (s[1] == '\0') return (uint32_t)(s[0] - '0') <= max_val;
    if (s[1] >= '0' && s[1] <= '9' && s[2] == '\0') {
        uint32_t v = (uint32_t)(s[0] - '0') * 10u + (uint32_t)(s[1] - '0');
        return v <= max_val;
    }
    return false;
}

bool pir_asm_arm32_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    unsigned char c0 = (unsigned char)name[0];
    if (c0 >= 'A' && c0 <= 'Z') c0 = (unsigned char)(c0 + ('a' - 'A'));
    if ((c0 == 'r' || c0 == 's' || c0 == 'd' || c0 == 'q') &&
        match_reg_num_range(name + 1, 31u)) {
        return true;
    }
    static const char *const RESERVED[] = {
        "sp", "lr", "pc", "ip", "fp", "sl", "sb", "apsr", "fpscr", "primask", "cpsr"
    };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

const char *pir_asm_arm32_gp_name(uint32_t reg_num) {
    static const char *const N[16] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc"
    };
    return N[reg_num & 15u];
}

const char *pir_asm_arm32_cond_str(MCond c) {
    static const char *const CC[16] = {
        [MCOND_EQ] = "eq", [MCOND_NE] = "ne", [MCOND_CS] = "hs", [MCOND_CC] = "lo",
        [MCOND_MI] = "mi", [MCOND_PL] = "pl", [MCOND_VS] = "vs", [MCOND_VC] = "vc",
        [MCOND_HI] = "hi", [MCOND_LS] = "ls", [MCOND_GE] = "ge", [MCOND_LT] = "lt",
        [MCOND_GT] = "gt", [MCOND_LE] = "le", [MCOND_P]  = "vs", [MCOND_NP] = "vc"
    };
    return ((unsigned)c < 16u) ? CC[(unsigned)c] : "eq";
}

void pir_asm_arm32_emit_reg_list(FILE *out, uint32_t mask) {
    fputc('{', out);
    bool first = true;
    for (uint32_t i = 0u; i < 16u; ++i) {
        if ((mask & (1u << i)) != 0u) {
            if (!first) fputs(", ", out);
            fputs(pir_asm_arm32_gp_name(i), out);
            first = false;
        }
    }
    fputc('}', out);
}

bool pir_asm_x86_needs_sym_quote(const char *s) {
    static const char *const RESERVED[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "rip",
        "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp", "eip",
        "ax",  "bx",  "cx",  "dx",  "si",  "di",  "bp",  "sp",  "ip",
        "al",  "bl",  "cl",  "dl",  "ah",  "bh",  "ch",  "dh",
        "sil", "dil", "bpl", "spl",
        "cs",  "ds",  "es",  "fs",  "gs",  "ss",  "st",
        "eiz", "riz", "rflags", "eflags", "flags", "mxcsr", "ssp", "fpcr", "fpsr",
        "byte", "word", "dword", "qword", "tbyte", "oword",
        "mmword", "xmmword", "ymmword", "zmmword", "fword", "xword",
        "long", "float", "double",
        "ptr", "offset", "short", "near", "far", "flat", "seg",
        "not", "and", "or", "xor", "shl", "shr", "mod"
    };
    if (!s || !s[0]) return true;
    if (pir_asm_name_in_list(s, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true)) {
        return true;
    }
    char lo[16];
    size_t len = strlen(s);
    if (len >= sizeof(lo)) return false;
    for (size_t i = 0u; i <= len; ++i) {
        unsigned char c = (unsigned char)s[i];
        lo[i] = (char)((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c);
    }
    if (lo[0] == 'r' && lo[1] >= '8' && lo[1] <= '9') {
        if (len == 2u) return true;
        if (len == 3u && (lo[2] == 'b' || lo[2] == 'w' || lo[2] == 'd')) return true;
    }
    if (lo[0] == 'r' && lo[1] >= '1' && lo[1] <= '3' && lo[2] >= '0' && lo[2] <= '9') {
        uint32_t rv = (uint32_t)(lo[1] - '0') * 10u + (uint32_t)(lo[2] - '0');
        if (rv >= 10u && rv <= 31u) {
            if (len == 3u) return true;
            if (len == 4u && (lo[3] == 'b' || lo[3] == 'w' || lo[3] == 'd')) return true;
        }
    }
    if ((lo[0] == 'x' || lo[0] == 'y' || lo[0] == 'z') &&
        lo[1] == 'm' && lo[2] == 'm' && lo[3] >= '0' && lo[3] <= '9') {
        if (len == 4u) return true;
        if (len == 5u && lo[4] >= '0' && lo[4] <= '9' && lo[3] != '0') {
            uint32_t v = (uint32_t)(lo[3] - '0') * 10u + (uint32_t)(lo[4] - '0');
            if (v <= 31u) return true;
        }
    }
    if (len == 4u && lo[0] == 't' && lo[1] == 'm' && lo[2] == 'm' &&
        lo[3] >= '0' && lo[3] <= '7') {
        return true;
    }
    if (len == 3u &&
        ((lo[0] == 'm' && lo[1] == 'm') ||
         (lo[0] == 's' && lo[1] == 't') ||
         (lo[0] == 'f' && lo[1] == 'p')) &&
        lo[2] >= '0' && lo[2] <= '7') {
        return true;
    }
    if (len == 2u && lo[0] == 'k' && lo[1] >= '0' && lo[1] <= '7') return true;
    if (((lo[0] == 'c' && lo[1] == 'r') ||
         (lo[0] == 'd' && (lo[1] == 'r' || lo[1] == 'b'))) &&
        lo[2] >= '0' && lo[2] <= '9') {
        if (len == 3u) return true;
        if (len == 4u && lo[2] == '1' && lo[3] >= '0' && lo[3] <= '5') return true;
    }
    return false;
}

const char *pir_asm_x86_cc_str(MCond c) {
    static const char *const CC[16] = {
        [MCOND_EQ] = "e",  [MCOND_NE] = "ne", [MCOND_CS] = "ae", [MCOND_CC] = "b",
        [MCOND_MI] = "s",  [MCOND_PL] = "ns", [MCOND_VS] = "o",  [MCOND_VC] = "no",
        [MCOND_HI] = "a",  [MCOND_LS] = "be", [MCOND_GE] = "ge", [MCOND_LT] = "l",
        [MCOND_GT] = "g",  [MCOND_LE] = "le", [MCOND_P]  = "p",  [MCOND_NP] = "np"
    };
    return ((unsigned)c < 16u) ? CC[(unsigned)c] : "e";
}

const char *pir_asm_x86_ptr_qual(uint8_t width) {
    if (width == 1u)  return "byte ptr";
    if (width == 2u)  return "word ptr";
    if (width == 4u)  return "dword ptr";
    if (width == 8u)  return "qword ptr";
    if (width == 32u) return "ymmword ptr";
    if (width == 64u) return "zmmword ptr";
    return "xmmword ptr";
}

bool pir_asm_mips_needs_sym_quote(const char *s) {
    if (!s || !s[0]) return true;
    static const char *const KW[] = {
        "zero", "at", "gp", "sp", "fp", "ra",
        "v0", "v1", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
        "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8",
        "k0", "k1"
    };
    return pir_asm_name_in_list(s, KW, sizeof(KW) / sizeof(KW[0]), false);
}

void pir_asm_mips_emit_bcc(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                           MCond c, const char *rs1, const char *rs2, uint32_t dst_blk,
                           bool need_branch_relax, uint32_t *local_seq) {
    static const struct { const char *slt; bool swap; bool want_ne; } SLT[16] = {
        [MCOND_LT] = { "slt",  false, true  }, [MCOND_GE] = { "slt",  false, false },
        [MCOND_GT] = { "slt",  true,  true  }, [MCOND_LE] = { "slt",  true,  false },
        [MCOND_CC] = { "sltu", false, true  }, [MCOND_CS] = { "sltu", false, false },
        [MCOND_HI] = { "sltu", true,  true  }, [MCOND_LS] = { "sltu", true,  false }
    };
    const char *lp = pir_asm_lbl_pfx(target);
    unsigned idx = (unsigned)c;
    const char *a, *b, *mn, *inv;
    if (idx < 16u && SLT[idx].slt) {
        fprintf(out, "\t%s $1, %s, %s\n", SLT[idx].slt,
                SLT[idx].swap ? rs2 : rs1, SLT[idx].swap ? rs1 : rs2);
        a   = "$1";
        b   = "$0";
        mn  = SLT[idx].want_ne ? "bne" : "beq";
        inv = SLT[idx].want_ne ? "beq" : "bne";
    } else {
        a   = rs1;
        b   = rs2;
        mn  = (c == MCOND_EQ) ? "beq" : "bne";
        inv = (c == MCOND_EQ) ? "bne" : "beq";
    }
    if (need_branch_relax) {
        uint32_t seq = (*local_seq)++;
        fprintf(out, "\t%s %s, %s, %sBRX%u\n\tnop\n", inv, a, b, lp, seq);
        fprintf(out, "\tj %sBB%u_%u\n\tnop\n", lp, fn_index, dst_blk);
        fprintf(out, "%sBRX%u:\n", lp, seq);
    } else {
        fprintf(out, "\t%s %s, %s, %sBB%u_%u\n\tnop\n", mn, a, b, lp, fn_index, dst_blk);
    }
}

bool pir_asm_rv_needs_sym_quote(const char *s) {
    if (!s || !s[0]) return true;
    static const char *const RESERVED[] = {
        "zero", "ra", "sp", "gp", "tp", "fp",
        "t0", "t1", "t2", "t3", "t4", "t5", "t6",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11",
        "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
        "ft0", "ft1", "ft2", "ft3", "ft4", "ft5", "ft6", "ft7", "ft8", "ft9", "ft10", "ft11",
        "fs0", "fs1", "fs2", "fs3", "fs4", "fs5", "fs6", "fs7", "fs8", "fs9", "fs10", "fs11",
        "fa0", "fa1", "fa2", "fa3", "fa4", "fa5", "fa6", "fa7"
    };
    if (pir_asm_name_in_list(s, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), false)) {
        return true;
    }
    return (s[0] == 'x' || s[0] == 'f') && match_reg_num_range(s + 1, 31u);
}

const char *pir_asm_rv_bcc_mnem(MCond c, bool *out_swap) {
    static const struct { const char *mn; bool swap; } TBL[16] = {
        [MCOND_EQ] = { "beq",  false }, [MCOND_NE] = { "bne",  false },
        [MCOND_LT] = { "blt",  false }, [MCOND_GE] = { "bge",  false },
        [MCOND_GT] = { "blt",  true  }, [MCOND_LE] = { "bge",  true  },
        [MCOND_CC] = { "bltu", false }, [MCOND_CS] = { "bgeu", false },
        [MCOND_HI] = { "bltu", true  }, [MCOND_LS] = { "bgeu", true  }
    };
    unsigned idx = (unsigned)c;
    if (idx < 16u && TBL[idx].mn) {
        *out_swap = TBL[idx].swap;
        return TBL[idx].mn;
    }
    *out_swap = false;
    return "beq";
}

void pir_asm_ppc_prepare_op_sym(FILE *out, const PirTargetSpec *target,
                                const char *name, const char *tag,
                                uint32_t *local_seq, char *alias_buf, size_t alias_sz) {
    if (pir_asm_is_bare_ident(name, false, false)) {
        alias_buf[0] = '\0';
        return;
    }
    uint32_t seq = (*local_seq)++;
    const char *lp = pir_asm_lbl_pfx(target);
    snprintf(alias_buf, alias_sz, "%s%s%u", lp, tag, seq);
    fprintf(out, "\t.set %s, ", alias_buf);
    pir_asm_emit_sym(out, target, name, NULL, NULL);
    fputc('\n', out);
}

void pir_asm_ppc_emit_bc(FILE *out, const PirTargetSpec *target, uint32_t fn_index,
                         MCond c, uint32_t dst_blk,
                         bool need_branch_relax, uint32_t *local_seq) {
    static const struct { const char *mn; const char *inv; } TBL[16] = {
        [MCOND_EQ] = { "beq", "bne" }, [MCOND_NE] = { "bne", "beq" },
        [MCOND_LT] = { "blt", "bge" }, [MCOND_CC] = { "blt", "bge" }, [MCOND_MI] = { "blt", "bge" },
        [MCOND_GE] = { "bge", "blt" }, [MCOND_CS] = { "bge", "blt" }, [MCOND_PL] = { "bge", "blt" },
        [MCOND_GT] = { "bgt", "ble" }, [MCOND_HI] = { "bgt", "ble" },
        [MCOND_LE] = { "ble", "bgt" }, [MCOND_LS] = { "ble", "bgt" },
        [MCOND_VS] = { "bun", "bnu" }, [MCOND_P]  = { "bun", "bnu" },
        [MCOND_VC] = { "bnu", "bun" }, [MCOND_NP] = { "bnu", "bun" }
    };
    const char *lp = pir_asm_lbl_pfx(target);
    unsigned idx = (unsigned)c;
    const char *mn  = (idx < 16u && TBL[idx].mn) ? TBL[idx].mn  : "beq";
    const char *inv = (idx < 16u && TBL[idx].mn) ? TBL[idx].inv : "bne";
    if (need_branch_relax) {
        uint32_t seq = (*local_seq)++;
        fprintf(out, "\t%s %sBRX%u\n", inv, lp, seq);
        fprintf(out, "\tb %sBB%u_%u\n", lp, fn_index, dst_blk);
        fprintf(out, "%sBRX%u:\n", lp, seq);
    } else {
        fprintf(out, "\t%s %sBB%u_%u\n", mn, lp, fn_index, dst_blk);
    }
}

void pir_asm_sparc_emit_mem_op(FILE *out, const char *mnem, const char *reg,
                               const char *base, int64_t imm, bool is_store) {
    if (is_store) {
        if (imm == 0)     fprintf(out, "\t%s %s, [%s]\n", mnem, reg, base);
        else if (imm > 0) fprintf(out, "\t%s %s, [%s+%" PRId64 "]\n", mnem, reg, base, imm);
        else              fprintf(out, "\t%s %s, [%s%" PRId64 "]\n", mnem, reg, base, imm);
    } else {
        if (imm == 0)     fprintf(out, "\t%s [%s], %s\n", mnem, base, reg);
        else if (imm > 0) fprintf(out, "\t%s [%s+%" PRId64 "], %s\n", mnem, base, imm, reg);
        else              fprintf(out, "\t%s [%s%" PRId64 "], %s\n", mnem, base, imm, reg);
    }
}
