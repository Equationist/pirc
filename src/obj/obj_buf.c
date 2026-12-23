/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "common/symset.h"
#include "lower/lower.h"
#include "target/target.h"

static char *obj_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) abort();
    memcpy(p, s, n + 1u);
    return p;
}

void pir_obj_init(PirObj *obj, const PirTargetSpec *target) {
    memset(obj, 0, sizeof(*obj));
    obj->target = target;
}

void pir_obj_destroy(PirObj *obj) {
    for (uint32_t i = 0u; i < obj->sec_len; ++i) {
        free(obj->secs[i].name);
        free(obj->secs[i].data);
        free(obj->secs[i].relocs);
    }
    free(obj->secs);
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        free(obj->syms[i].name);
    }
    free(obj->syms);
    free(obj->sym_ht);
    memset(obj, 0, sizeof(*obj));
}

typedef struct {
    const char *name;
    bool        is_exec;
    bool        is_write;
    bool        is_nobits;
    bool        is_tls;
    bool        canonical; /* Recognizable by pir_obj_get_custom_section() */
    uint8_t     align;     /* 0 => arch text align (TEXT) or ptr_bytes (INIT/FINI) */
} ObjStdSecDesc;

static const ObjStdSecDesc STD_SEC_DESCS[] = {
    [PIR_SEC_TEXT]       = { ".text",         true,  false, false, false, true,  0u },
    [PIR_SEC_RODATA]     = { ".rodata",       false, false, false, false, true,  1u },
    [PIR_SEC_DATA]       = { ".data",         false, true,  false, false, true,  1u },
    [PIR_SEC_BSS]        = { ".bss",          false, true,  true,  false, true,  1u },
    [PIR_SEC_TDATA]      = { ".tdata",        false, true,  false, true,  true,  1u },
    [PIR_SEC_TBSS]       = { ".tbss",         false, true,  true,  true,  true,  1u },
    [PIR_SEC_TLV_VARS]   = { "__thread_vars", false, true,  false, false, false, 8u },
    [PIR_SEC_INIT_ARRAY] = { ".init_array",   false, true,  false, false, true,  0u },
    [PIR_SEC_FINI_ARRAY] = { ".fini_array",   false, true,  false, false, true,  0u },
    [PIR_SEC_CUSTOM]     = { ".custom",       false, true,  false, false, false, 1u },
};

typedef struct {
    uint8_t text_align; /* 0 => default 4 */
    uint8_t nop_len;
    uint8_t nop[4];
} ObjArchCodeProps;

static const ObjArchCodeProps ARCH_CODE_PROPS[] = {
    [PIR_ARCH_X86_64]      = { 4u, 1u, { 0x90u } },
    [PIR_ARCH_I386]        = { 4u, 1u, { 0x90u } },
    [PIR_ARCH_ARM64]       = { 4u, 4u, { 0x1Fu, 0x20u, 0x03u, 0xD5u } },
    [PIR_ARCH_RV32EC]      = { 2u, 2u, { 0x01u, 0x00u } },
    [PIR_ARCH_RV32]        = { 4u, 4u, { 0x13u, 0x00u, 0x00u, 0x00u } },
    [PIR_ARCH_RV64]        = { 4u, 4u, { 0x13u, 0x00u, 0x00u, 0x00u } },
    [PIR_ARCH_LOONGARCH64] = { 4u, 4u, { 0x00u, 0x00u, 0x40u, 0x03u } },
    [PIR_ARCH_PPC32]       = { 4u, 4u, { 0x60u, 0x00u, 0x00u, 0x00u } },
    [PIR_ARCH_PPC64]       = { 4u, 4u, { 0x60u, 0x00u, 0x00u, 0x00u } },
    [PIR_ARCH_SPARC32]     = { 4u, 4u, { 0x01u, 0x00u, 0x00u, 0x00u } },
    [PIR_ARCH_SPARC64]     = { 4u, 4u, { 0x01u, 0x00u, 0x00u, 0x00u } },
    [PIR_ARCH_ARM32]       = { 4u, 4u, { 0x00u, 0x00u, 0xA0u, 0xE1u } },
    [PIR_ARCH_THUMB2]      = { 2u, 2u, { 0x00u, 0xBFu } },
    [PIR_ARCH_THUMB1]      = { 2u, 2u, { 0xC0u, 0x46u } },
    [PIR_ARCH_S390X]       = { 4u, 2u, { 0x07u, 0x00u } },
    [PIR_ARCH_M68K]        = { 2u, 2u, { 0x4Eu, 0x71u } },
    [PIR_ARCH_AVR]         = { 2u, 0u, { 0u } },
    [PIR_ARCH_MSP430]      = { 2u, 0u, { 0u } },
    [PIR_ARCH_PIC18]       = { 2u, 0u, { 0u } },
    [PIR_ARCH_PIC16]       = { 2u, 0u, { 0u } },
    [PIR_ARCH_I8051]       = { 1u, 0u, { 0u } },
    [PIR_ARCH_Z80]         = { 1u, 0u, { 0u } },
    [PIR_ARCH_MOS6502]     = { 1u, 0u, { 0u } },
    [PIR_ARCH_MOS65C02]    = { 1u, 0u, { 0u } },
    [PIR_ARCH_MOS65816]    = { 1u, 0u, { 0u } },
    [PIR_ARCH_STM8]        = { 1u, 0u, { 0u } },
    [PIR_ARCH_I8086]       = { 1u, 0u, { 0u } },
};

static uint32_t obj_default_text_align(const PirObj *obj) {
    if (!obj || !obj->target) return 4u;
    size_t idx = (size_t)obj->target->arch;
    if (idx < sizeof(ARCH_CODE_PROPS) / sizeof(ARCH_CODE_PROPS[0]) &&
        ARCH_CODE_PROPS[idx].text_align != 0u) {
        return ARCH_CODE_PROPS[idx].text_align;
    }
    return 4u;
}

uint32_t pir_obj_get_section(PirObj *obj, PirObjSecKind kind, const char *custom_name) {
    if (kind == PIR_SEC_CUSTOM && custom_name && custom_name[0]) {
        return pir_obj_get_custom_section(obj, custom_name, false, true, false, false);
    }
    for (uint32_t i = 0u; i < obj->sec_len; ++i) {
        if (obj->secs[i].kind == kind) return i;
    }
    if (obj->sec_len == obj->sec_cap) {
        uint32_t nc = obj->sec_cap ? obj->sec_cap * 2u : 8u;
        PirObjSec *ns = (PirObjSec *)realloc(obj->secs, (size_t)nc * sizeof(PirObjSec));
        if (!ns) abort();
        obj->secs = ns;
        obj->sec_cap = nc;
    }
    uint32_t idx = obj->sec_len++;
    PirObjSec *s = &obj->secs[idx];
    memset(s, 0, sizeof(*s));
    const ObjStdSecDesc *d = &STD_SEC_DESCS[(size_t)kind < (sizeof(STD_SEC_DESCS) / sizeof(STD_SEC_DESCS[0]))
                                            ? (size_t)kind : (size_t)PIR_SEC_DATA];
    s->kind      = kind;
    s->name      = obj_strdup(d->name);
    s->is_exec   = d->is_exec;
    s->is_write  = d->is_write;
    s->is_nobits = d->is_nobits;
    s->is_tls    = d->is_tls;
    if (d->align != 0u) {
        s->align = d->align;
    } else if (kind == PIR_SEC_TEXT) {
        s->align = obj_default_text_align(obj);
    } else {
        s->align = (obj->target && obj->target->ptr_bytes > 0u) ? obj->target->ptr_bytes : 8u;
    }
    return idx;
}

static bool obj_canonical_sec_kind(const char *name, PirObjSecKind *out_kind) {
    for (size_t i = 0u; i < sizeof(STD_SEC_DESCS) / sizeof(STD_SEC_DESCS[0]); ++i) {
        if (STD_SEC_DESCS[i].canonical && strcmp(name, STD_SEC_DESCS[i].name) == 0) {
            *out_kind = (PirObjSecKind)i;
            return true;
        }
    }
    return false;
}

static void obj_merge_sec_flags(PirObjSec *s, bool is_exec, bool is_write,
                                bool is_nobits, bool is_tls) {
    if (is_exec)  s->is_exec  = true;
    if (is_write) s->is_write = true;
    if (is_tls)   s->is_tls   = true;
    if (s->is_nobits && !is_nobits) {
        s->is_nobits = false;
        if (s->len > 0u) {
            uint8_t *z = (uint8_t *)calloc(1u, (size_t)s->len);
            if (!z) abort();
            s->data = z;
            s->cap  = s->len;
        }
    }
}

uint32_t pir_obj_get_custom_section(PirObj *obj, const char *name,
                                    bool is_exec, bool is_write, bool is_nobits, bool is_tls) {
    PirObjSecKind canon_kind;
    if (obj_canonical_sec_kind(name, &canon_kind)) {
        uint32_t idx = pir_obj_get_section(obj, canon_kind, NULL);
        obj_merge_sec_flags(&obj->secs[idx], is_exec, is_write, is_nobits, is_tls);
        return idx;
    }
    for (uint32_t i = 0u; i < obj->sec_len; ++i) {
        if (strcmp(obj->secs[i].name, name) == 0) {
            obj_merge_sec_flags(&obj->secs[i], is_exec, is_write, is_nobits, is_tls);
            return i;
        }
    }
    if (obj->sec_len == obj->sec_cap) {
        uint32_t nc = obj->sec_cap ? obj->sec_cap * 2u : 8u;
        PirObjSec *ns = (PirObjSec *)realloc(obj->secs, (size_t)nc * sizeof(PirObjSec));
        if (!ns) abort();
        obj->secs = ns;
        obj->sec_cap = nc;
    }
    uint32_t idx = obj->sec_len++;
    PirObjSec *s = &obj->secs[idx];
    memset(s, 0, sizeof(*s));
    s->kind      = PIR_SEC_CUSTOM;
    s->name      = obj_strdup(name);
    s->align     = is_exec ? obj_default_text_align(obj) : 1u;
    s->is_exec   = is_exec;
    s->is_write  = is_write;
    s->is_nobits = is_nobits;
    s->is_tls    = is_tls;
    return idx;
}

static void sec_reserve(PirObjSec *s, uint64_t extra) {
    if (s->is_nobits) return;
    uint64_t need = s->len + extra;
    if (need <= s->cap) return;
    uint64_t nc = s->cap ? s->cap * 2u : 256u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(s->data, (size_t)nc);
    if (!nd) abort();
    s->data = nd;
    s->cap  = nc;
}

static uint8_t obj_arch_nop(const PirTargetSpec *t, uint8_t out[4]) {
    if (!t) return 0u;
    if (t->arch == PIR_ARCH_RV32 && t->caps.has_rvc) {
        out[0] = 0x01u; out[1] = 0x00u; /* C.NOP */
        return 2u;
    }
    size_t idx = (size_t)t->arch;
    if (idx >= sizeof(ARCH_CODE_PROPS) / sizeof(ARCH_CODE_PROPS[0]) ||
        ARCH_CODE_PROPS[idx].nop_len == 0u) {
        return 0u;
    }
    const ObjArchCodeProps *p = &ARCH_CODE_PROPS[idx];
    memcpy(out, p->nop, p->nop_len);
    if ((t->arch == PIR_ARCH_PPC32 || t->arch == PIR_ARCH_PPC64) && !t->is_big_endian) {
        out[0] = 0x00u;
        out[3] = 0x60u;
    }
    return p->nop_len;
}

void pir_obj_sec_align(PirObj *obj, uint32_t sec_idx, uint32_t align) {
    if (align <= 1u) return;
    PirObjSec *s = &obj->secs[sec_idx];
    if (align > s->align) s->align = align;
    uint64_t mask = (uint64_t)align - 1u;
    uint64_t rem  = s->len & mask;
    if (rem == 0u) return;
    uint64_t pad = (uint64_t)align - rem;
    if (s->is_nobits) {
        s->len += pad;
        return;
    }
    uint8_t nop[4];
    uint8_t nop_len = s->is_exec ? obj_arch_nop(obj->target, nop) : 0u;
    if (nop_len != 0u &&
        (s->len & ((uint64_t)nop_len - 1u)) == 0u &&
        (pad & ((uint64_t)nop_len - 1u)) == 0u) {
        sec_reserve(s, pad);
        if (nop_len == 1u) {
            memset(s->data + s->len, nop[0], (size_t)pad);
        } else {
            for (uint64_t i = 0u; i < pad; i += nop_len) {
                memcpy(s->data + s->len + i, nop, nop_len);
            }
        }
        s->len += pad;
    } else {
        pir_obj_emit_zeros(obj, sec_idx, pad);
    }
}

void pir_obj_emit_bytes(PirObj *obj, uint32_t sec_idx, const void *src, uint64_t n) {
    if (n == 0u) return;
    PirObjSec *s = &obj->secs[sec_idx];
    if (s->is_nobits) {
        s->len += n;
        return;
    }
    sec_reserve(s, n);
    memcpy(s->data + s->len, src, (size_t)n);
    s->len += n;
}

void pir_obj_emit_zeros(PirObj *obj, uint32_t sec_idx, uint64_t n) {
    if (n == 0u) return;
    PirObjSec *s = &obj->secs[sec_idx];
    if (s->is_nobits) {
        s->len += n;
        return;
    }
    sec_reserve(s, n);
    memset(s->data + s->len, 0, (size_t)n);
    s->len += n;
}

void pir_obj_emit_u8(PirObj *obj, uint32_t sec_idx, uint8_t v) {
    pir_obj_emit_bytes(obj, sec_idx, &v, 1u);
}

void pir_obj_emit_u16_le(PirObj *obj, uint32_t sec_idx, uint16_t v) {
    uint8_t b[2];
    pir_buf_patch_u16(b, v, false);
    pir_obj_emit_bytes(obj, sec_idx, b, 2u);
}

void pir_obj_emit_u32_le(PirObj *obj, uint32_t sec_idx, uint32_t v) {
    uint8_t b[4];
    pir_buf_patch_u32(b, v, false);
    pir_obj_emit_bytes(obj, sec_idx, b, 4u);
}

void pir_obj_emit_u64_le(PirObj *obj, uint32_t sec_idx, uint64_t v) {
    uint8_t b[8];
    pir_buf_patch_u64(b, v, false);
    pir_obj_emit_bytes(obj, sec_idx, b, 8u);
}

void pir_obj_emit_u16_be(PirObj *obj, uint32_t sec_idx, uint16_t v) {
    uint8_t b[2];
    pir_buf_patch_u16(b, v, true);
    pir_obj_emit_bytes(obj, sec_idx, b, 2u);
}

void pir_obj_emit_u32_be(PirObj *obj, uint32_t sec_idx, uint32_t v) {
    uint8_t b[4];
    pir_buf_patch_u32(b, v, true);
    pir_obj_emit_bytes(obj, sec_idx, b, 4u);
}

void pir_obj_emit_u64_be(PirObj *obj, uint32_t sec_idx, uint64_t v) {
    uint8_t b[8];
    pir_buf_patch_u64(b, v, true);
    pir_obj_emit_bytes(obj, sec_idx, b, 8u);
}

void pir_obj_emit_u16(PirObj *obj, uint32_t sec_idx, uint16_t v) {
    if (obj->target && obj->target->is_big_endian) pir_obj_emit_u16_be(obj, sec_idx, v);
    else                                           pir_obj_emit_u16_le(obj, sec_idx, v);
}

void pir_obj_emit_u32(PirObj *obj, uint32_t sec_idx, uint32_t v) {
    if (obj->target && obj->target->is_big_endian) pir_obj_emit_u32_be(obj, sec_idx, v);
    else                                           pir_obj_emit_u32_le(obj, sec_idx, v);
}

void pir_obj_emit_u64(PirObj *obj, uint32_t sec_idx, uint64_t v) {
    if (obj->target && obj->target->is_big_endian) pir_obj_emit_u64_be(obj, sec_idx, v);
    else                                           pir_obj_emit_u64_le(obj, sec_idx, v);
}

static void obj_patch_u16(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint16_t v, bool be) {
    if (sec_idx >= obj->sec_len || obj->secs[sec_idx].is_nobits ||
        !pir_obj_patch_sec_u16(&obj->secs[sec_idx], obj->secs[sec_idx].data, offset, v, be)) {
        abort();
    }
}

static void obj_patch_u32(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint32_t v, bool be) {
    if (sec_idx >= obj->sec_len || obj->secs[sec_idx].is_nobits ||
        !pir_obj_patch_sec_u32(&obj->secs[sec_idx], obj->secs[sec_idx].data, offset, v, be)) {
        abort();
    }
}

void pir_obj_patch_u16_le(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint16_t v) {
    obj_patch_u16(obj, sec_idx, offset, v, false);
}

void pir_obj_patch_u16_be(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint16_t v) {
    obj_patch_u16(obj, sec_idx, offset, v, true);
}

void pir_obj_patch_u32_le(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint32_t v) {
    obj_patch_u32(obj, sec_idx, offset, v, false);
}

void pir_obj_patch_u32_be(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint32_t v) {
    obj_patch_u32(obj, sec_idx, offset, v, true);
}

/* ---- Symbol table with open-addressed hash table ---- */

static inline bool obj_eff_raw_name(const PirObj *obj, bool raw_name) {
    return (obj->target && pir_asm_is_macho(obj->target)) ? raw_name : false;
}

static void sym_ht_rehash(PirObj *obj, uint32_t new_cap) {
    uint32_t *ht = (uint32_t *)calloc(new_cap, sizeof(uint32_t));
    if (!ht) abort();
    uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        bool eff_raw = obj_eff_raw_name(obj, obj->syms[i].raw_name);
        uint32_t slot = (pir_fnv1a32_str(obj->syms[i].name) ^ (eff_raw ? 0x9E3779B9u : 0u)) & mask;
        while (ht[slot] != 0u) slot = (slot + 1u) & mask;
        ht[slot] = i + 1u;
    }
    free(obj->sym_ht);
    obj->sym_ht     = ht;
    obj->sym_ht_cap = new_cap;
}

static uint32_t obj_find_sym(const PirObj *obj, const char *name, bool raw_name) {
    if (pir_sym_is_raw(name)) {
        name++;
        raw_name = true;
    }
    bool eff_raw = obj_eff_raw_name(obj, raw_name);
    if (obj->sym_ht_cap == 0u) return UINT32_MAX;
    uint32_t mask = obj->sym_ht_cap - 1u;
    uint32_t slot = (pir_fnv1a32_str(name) ^ (eff_raw ? 0x9E3779B9u : 0u)) & mask;
    while (obj->sym_ht[slot] != 0u) {
        uint32_t idx = obj->sym_ht[slot] - 1u;
        if (obj_eff_raw_name(obj, obj->syms[idx].raw_name) == eff_raw &&
            strcmp(obj->syms[idx].name, name) == 0) {
            return idx;
        }
        slot = (slot + 1u) & mask;
    }
    return UINT32_MAX;
}

uint32_t pir_obj_find_or_add_sym(PirObj *obj, const char *name, bool raw_name) {
    if (pir_sym_is_raw(name)) {
        name++;
        raw_name = true;
    }
    bool eff_raw = obj_eff_raw_name(obj, raw_name);
    if (obj->sym_ht_cap == 0u || (obj->sym_len + 1u) * 2u >= obj->sym_ht_cap) {
        sym_ht_rehash(obj, obj->sym_ht_cap ? obj->sym_ht_cap * 2u : 64u);
    }
    uint32_t mask = obj->sym_ht_cap - 1u;
    uint32_t slot = (pir_fnv1a32_str(name) ^ (eff_raw ? 0x9E3779B9u : 0u)) & mask;
    while (obj->sym_ht[slot] != 0u) {
        uint32_t idx = obj->sym_ht[slot] - 1u;
        if (obj_eff_raw_name(obj, obj->syms[idx].raw_name) == eff_raw &&
            strcmp(obj->syms[idx].name, name) == 0) {
            return idx;
        }
        slot = (slot + 1u) & mask;
    }
    if (obj->sym_len == obj->sym_cap) {
        uint32_t nc = obj->sym_cap ? obj->sym_cap * 2u : 32u;
        PirObjSym *ns = (PirObjSym *)realloc(obj->syms, (size_t)nc * sizeof(PirObjSym));
        if (!ns) abort();
        obj->syms    = ns;
        obj->sym_cap = nc;
    }
    uint32_t idx = obj->sym_len++;
    PirObjSym *sym = &obj->syms[idx];
    memset(sym, 0, sizeof(*sym));
    sym->name     = obj_strdup(name);
    sym->sec_idx  = UINT32_MAX;
    sym->bind     = PIR_SYM_GLOBAL; /* default for extern reference */
    sym->type     = PIR_SYM_NOTYPE;
    sym->raw_name = eff_raw;
    obj->sym_ht[slot] = idx + 1u;
    return idx;
}

uint32_t pir_obj_define_sym(PirObj *obj, const char *name, bool raw_name,
                            uint32_t sec_idx, uint64_t offset, uint64_t size,
                            PirObjSymBind bind, PirObjSymType type) {
    uint32_t idx = pir_obj_find_or_add_sym(obj, name, raw_name);
    PirObjSym *sym = &obj->syms[idx];
    sym->sec_idx    = sec_idx;
    sym->offset     = offset;
    sym->size       = size;
    sym->bind       = bind;
    sym->type       = type;
    sym->is_defined = true;
    return idx;
}

void pir_obj_set_sym_size(PirObj *obj, uint32_t sym_idx, uint64_t size) {
    obj->syms[sym_idx].size = size;
}

void pir_obj_set_sym_other(PirObj *obj, uint32_t sym_idx, uint8_t elf_other) {
    obj->syms[sym_idx].elf_other = elf_other;
}

void pir_obj_mark_weak_undef(PirObj *obj, const char *name) {
    uint32_t idx = pir_obj_find_or_add_sym(obj, name, false);
    if (!obj->syms[idx].is_defined) {
        obj->syms[idx].bind = PIR_SYM_WEAK_UNDEF;
    }
}

/* ---- Relocations ---- */

void pir_obj_add_reloc_sub(PirObj *obj, uint32_t sec_idx, uint64_t offset,
                           uint32_t sym_idx, uint32_t sub_sym_idx,
                           PirObjRelocKind kind, int64_t addend) {
    PirObjSec *s = &obj->secs[sec_idx];
    if (s->reloc_len == s->reloc_cap) {
        uint32_t nc = s->reloc_cap ? s->reloc_cap * 2u : 16u;
        PirObjReloc *nr = (PirObjReloc *)realloc(s->relocs, (size_t)nc * sizeof(PirObjReloc));
        if (!nr) abort();
        s->relocs    = nr;
        s->reloc_cap = nc;
    }
    PirObjReloc *r = &s->relocs[s->reloc_len++];
    r->offset      = offset;
    r->sym_idx     = sym_idx;
    r->sub_sym_idx = sub_sym_idx;
    r->kind        = kind;
    r->raw_type    = 0u;
    r->addend      = addend;
}

void pir_obj_add_reloc(PirObj *obj, uint32_t sec_idx, uint64_t offset,
                       uint32_t sym_idx, PirObjRelocKind kind, int64_t addend) {
    pir_obj_add_reloc_sub(obj, sec_idx, offset, sym_idx, UINT32_MAX, kind, addend);
}

void pir_obj_add_elf_reloc(PirObj *obj, uint32_t sec_idx, uint64_t offset,
                           uint32_t sym_idx, uint32_t elf_r_type, int64_t addend) {
    pir_obj_add_reloc_sub(obj, sec_idx, offset, sym_idx, UINT32_MAX, PIR_REL_ELF_RAW, addend);
    PirObjSec *s = &obj->secs[sec_idx];
    s->relocs[s->reloc_len - 1u].raw_type = elf_r_type;
}

/* ---- Shared Module Global / Data / TLS / Alias Emission ---- */

PirObjSymBind pir_obj_bind_from_linkage(PirLinkage linkage) {
    switch (linkage) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool obj_global_has_reloc(const PirGlobal *g) {
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        if (g->items[k].kind == PIR_GITEM_RELOC) return true;
    }
    return false;
}

static uint64_t obj_compute_global_bytes(const PirModule *mod, const PirTargetSpec *target,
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

bool pir_obj_sec_is_prefix(const char *sec, const char *pfx) {
    if (!sec || !pfx) return false;
    size_t n = strlen(pfx);
    return strncmp(sec, pfx, n) == 0 && (sec[n] == '\0' || sec[n] == '.');
}

bool pir_obj_mod_is_func_sym(const PirModule *mod, const char *name) {
    if (!mod || !name || mod->funcs.len == 0u) return false;
    const char *cur = name;
    for (uint32_t depth = 0u; depth <= 16u; ++depth) {
        for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
            if (mod->funcs.data[i].name && strcmp(mod->funcs.data[i].name, cur) == 0) {
                return true;
            }
        }
        if (mod->aliases.len == 0u) return false;
        const char *next = NULL;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            const PirAlias *al = &mod->aliases.data[i];
            if (al->name && strcmp(al->name, cur) == 0) {
                next = al->target;
                break;
            }
        }
        if (!next) return false;
        cur = next;
    }
    return false;
}

static void obj_build_func_symset(const PirModule *mod, PirSymSet *out) {
    pir_symset_init(out, mod->funcs.len + mod->aliases.len + 1u);
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (mod->funcs.data[i].name) pir_symset_insert(out, mod->funcs.data[i].name);
    }
    for (uint32_t hop = 0u; hop < 16u && mod->aliases.len > 0u; ++hop) {
        bool progress = false;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            const PirAlias *al = &mod->aliases.data[i];
            if (al->name && al->target &&
                pir_symset_contains(out, al->target) &&
                pir_symset_insert(out, al->name)) {
                progress = true;
            }
        }
        if (!progress) break;
    }
}

static void obj_emit_ptr_reloc(PirObj *obj, uint32_t sec_idx, const PirModule *mod,
                               const PirTargetSpec *target, const PirSymSet *func_syms,
                               const char *sym_name, int64_t sym_offset) {
    uint64_t off = obj->secs[sec_idx].len;
    uint32_t sym = pir_obj_find_or_add_sym(obj, sym_name, false);
    if (target->ptr_bytes == 8u) {
        pir_obj_emit_u64(obj, sec_idx, 0u);
        pir_obj_add_reloc(obj, sec_idx, off, sym, PIR_REL_ABS64, sym_offset);
    } else if (target->ptr_bytes == 2u) {
        pir_obj_emit_u16(obj, sec_idx, 0u);
        bool is_pm = (target->arch == PIR_ARCH_AVR || target->arch == PIR_ARCH_PIC24) &&
                     (func_syms ? pir_symset_contains(func_syms, sym_name)
                                : pir_obj_mod_is_func_sym(mod, sym_name));
        pir_obj_add_reloc(obj, sec_idx, off, sym, is_pm ? PIR_REL_ABS16_PM : PIR_REL_ABS16, sym_offset);
    } else {
        pir_obj_emit_u32(obj, sec_idx, 0u);
        pir_obj_add_reloc(obj, sec_idx, off, sym, PIR_REL_ABS32, sym_offset);
    }
}

static void obj_emit_scalar_item(PirObj *obj, uint32_t sec_idx, const PirModule *mod,
                                 const PirTargetSpec *target, const PirSymSet *func_syms,
                                 PirScalarType sc, uint64_t sz, const PirGlobalItem *gi) {
    if (gi->kind == PIR_GITEM_INT) {
        if (pir_scalar_is_float(sc)) {
            uint64_t fb = pir_gitem_float_bits(gi, sc);
            if (sc == PIR_SCALAR_F16)      pir_obj_emit_u16(obj, sec_idx, (uint16_t)(fb & 0xFFFFu));
            else if (sc == PIR_SCALAR_F32) pir_obj_emit_u32(obj, sec_idx, (uint32_t)(fb & 0xFFFFFFFFu));
            else                           pir_obj_emit_u64(obj, sec_idx, fb);
        } else if (sz == 16u) {
            uint64_t lo = gi->int_lo;
            uint64_t hi = gi->int_hi;
            if (gi->int_neg) {
                lo = UINT64_C(0) - lo;
                hi = ~hi + (lo == 0u ? 1u : 0u);
            }
            if (target->is_big_endian) {
                pir_obj_emit_u64_be(obj, sec_idx, hi);
                pir_obj_emit_u64_be(obj, sec_idx, lo);
            } else {
                pir_obj_emit_u64_le(obj, sec_idx, lo);
                pir_obj_emit_u64_le(obj, sec_idx, hi);
            }
        } else {
            uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
            if (sz == 1u)      pir_obj_emit_u8(obj, sec_idx, (uint8_t)(x & 0xFFu));
            else if (sz == 2u) pir_obj_emit_u16(obj, sec_idx, (uint16_t)(x & 0xFFFFu));
            else if (sz == 4u) pir_obj_emit_u32(obj, sec_idx, (uint32_t)(x & 0xFFFFFFFFu));
            else               pir_obj_emit_u64(obj, sec_idx, x);
        }
    } else if (gi->kind == PIR_GITEM_FLOAT) {
        uint64_t fb = pir_gitem_float_bits(gi, sc);
        if (sz == 2u)      pir_obj_emit_u16(obj, sec_idx, (uint16_t)(fb & 0xFFFFu));
        else if (sz == 4u) pir_obj_emit_u32(obj, sec_idx, (uint32_t)(fb & 0xFFFFFFFFu));
        else               pir_obj_emit_u64(obj, sec_idx, fb);
    } else if (gi->kind == PIR_GITEM_RELOC) {
        obj_emit_ptr_reloc(obj, sec_idx, mod, target, func_syms, gi->sym_name, gi->sym_offset);
    } else if (gi->kind == PIR_GITEM_ZERO) {
        pir_obj_emit_zeros(obj, sec_idx, gi->len > 0u ? gi->len : sz);
    }
}

static void obj_emit_global_items(PirObj *obj, uint32_t sec_idx,
                                  const PirModule *mod, const PirTargetSpec *target,
                                  const PirSymSet *func_syms, const PirGlobal *g) {
    if (g->is_zeroinit) {
        uint64_t sz = obj_compute_global_bytes(mod, target, g);
        pir_obj_emit_zeros(obj, sec_idx, sz);
        return;
    }
    if (g->has_type && g->type.kind == PIR_TYPE_VECTOR) {
        if (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO) {
            pir_obj_emit_zeros(obj, sec_idx, obj_compute_global_bytes(mod, target, g));
            return;
        }
        PirScalarType elem = pir_vec_elem_scalar(g->type.u.vec);
        uint32_t lanes = pir_vec_lanes(g->type.u.vec);
        uint64_t esz = pir_scalar_bits(elem, target->ptr_bytes) / 8u;
        for (uint32_t l = 0u; l < lanes; ++l) {
            if (l < g->item_count) {
                obj_emit_scalar_item(obj, sec_idx, mod, target, func_syms, elem, esz, &g->items[l]);
            } else {
                pir_obj_emit_zeros(obj, sec_idx, esz);
            }
        }
        return;
    }
    if (g->has_type && g->type.kind == PIR_TYPE_SCALAR && g->item_count == 1u) {
        PirTypeLayout ly = pir_type_layout(mod, target, g->type);
        obj_emit_scalar_item(obj, sec_idx, mod, target, func_syms, g->type.u.scalar, ly.size, &g->items[0]);
        return;
    }
    uint64_t start_len = obj->secs[sec_idx].len;
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *gi = &g->items[k];
        switch (gi->kind) {
            case PIR_GITEM_BYTES:
                pir_obj_emit_bytes(obj, sec_idx, gi->bytes, gi->len);
                break;
            case PIR_GITEM_ZERO:
                pir_obj_emit_zeros(obj, sec_idx, gi->len > 0u ? gi->len : 1u);
                break;
            case PIR_GITEM_INT:
                if (gi->item_scalar != PIR_SCALAR_VOID) {
                    uint64_t sz = pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u;
                    obj_emit_scalar_item(obj, sec_idx, mod, target, func_syms, gi->item_scalar, sz, gi);
                } else {
                    uint8_t b = (uint8_t)(gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo);
                    pir_obj_emit_u8(obj, sec_idx, b);
                }
                break;
            case PIR_GITEM_FLOAT:
                if (gi->item_scalar != PIR_SCALAR_VOID) {
                    uint64_t sz = pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u;
                    obj_emit_scalar_item(obj, sec_idx, mod, target, func_syms, gi->item_scalar, sz, gi);
                } else {
                    pir_obj_emit_u64(obj, sec_idx, gi->float_bits);
                }
                break;
            case PIR_GITEM_RELOC:
                obj_emit_ptr_reloc(obj, sec_idx, mod, target, func_syms, gi->sym_name, gi->sym_offset);
                break;
            case PIR_GITEM_REL32: {
                uint64_t off = obj->secs[sec_idx].len;
                uint32_t sym  = pir_obj_find_or_add_sym(obj, gi->sym_name, false);
                uint32_t base = pir_obj_find_or_add_sym(obj, gi->rel_base, false);
                pir_obj_emit_u32(obj, sec_idx, 0u);
                pir_obj_add_reloc_sub(obj, sec_idx, off, sym, base, PIR_REL_REL32, gi->sym_offset);
                break;
            }
        }
    }
    if (obj->secs[sec_idx].len == start_len) {
        pir_obj_emit_zeros(obj, sec_idx, 1u);
    }
}

static uint32_t obj_select_global_section(PirObj *obj, const PirTargetSpec *target,
                                          const PirGlobal *g, bool has_reloc, bool all_zero) {
    PirObjFormat fmt = pir_asm_obj_format(target);

    /* AVR Harvard Flash PROGMEM (addrspace(1)) is always read-only in Flash, even with ptr relocs. */
    if (target && target->arch == PIR_ARCH_AVR && g->addrspace == 1u) {
        const char *psec = (g->section && g->section[0] != '\0') ? g->section : ".progmem.data";
        return pir_obj_get_custom_section(obj, psec, false, false, false, false);
    }

    if (g->section && g->section[0] != '\0') {
        if (pir_obj_sec_is_prefix(g->section, ".init_array") ||
            pir_obj_sec_is_prefix(g->section, ".preinit_array")) {
            if (fmt != PIR_OBJ_ELF || strcmp(g->section, ".init_array") == 0) {
                return pir_obj_get_section(obj, PIR_SEC_INIT_ARRAY, NULL);
            }
            uint32_t idx = pir_obj_get_custom_section(obj, g->section, false, true, false, false);
            if (target && target->ptr_bytes > obj->secs[idx].align) {
                obj->secs[idx].align = target->ptr_bytes;
            }
            return idx;
        }
        if (pir_obj_sec_is_prefix(g->section, ".fini_array")) {
            if (fmt != PIR_OBJ_ELF || strcmp(g->section, ".fini_array") == 0) {
                return pir_obj_get_section(obj, PIR_SEC_FINI_ARRAY, NULL);
            }
            uint32_t idx = pir_obj_get_custom_section(obj, g->section, false, true, false, false);
            if (target && target->ptr_bytes > obj->secs[idx].align) {
                obj->secs[idx].align = target->ptr_bytes;
            }
            return idx;
        }
        bool is_avr_progmem = (target && target->arch == PIR_ARCH_AVR &&
                               g->seg == PIR_GSEG_RODATA &&
                               pir_obj_sec_is_prefix(g->section, ".progmem"));
        bool is_w = !is_avr_progmem && ((g->seg != PIR_GSEG_RODATA) || has_reloc);
        bool is_tls = (g->seg == PIR_GSEG_TLS) && pir_target_has_native_tls(target);
        bool is_nobits = all_zero && !has_reloc;
        if (fmt == PIR_OBJ_MACHO && strchr(g->section, ',') == NULL) {
            const char *mseg = NULL, *msec = NULL, *mtype = NULL;
            if (pir_asm_map_elf_to_macho_sec(g->section, false, is_w, is_nobits, &mseg, &msec, &mtype)) {
                if (strcmp(mseg, "__TEXT") == 0 && strcmp(msec, "__const") == 0) {
                    return pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
                }
                if (strcmp(mseg, "__DATA_CONST") == 0 && strcmp(msec, "__const") == 0) {
                    return pir_obj_get_custom_section(obj, "__DATA_CONST,__const", false, true, false, false);
                }
                if (strcmp(mseg, "__DATA") == 0 && strcmp(msec, "__bss") == 0) {
                    return pir_obj_get_section(obj, PIR_SEC_BSS, NULL);
                }
                if (strcmp(mseg, "__DATA") == 0 && strcmp(msec, "__data") == 0) {
                    return pir_obj_get_section(obj, PIR_SEC_DATA, NULL);
                }
                if (strcmp(mseg, "__TEXT") == 0 && strcmp(msec, "__text") == 0) {
                    return pir_obj_get_section(obj, PIR_SEC_TEXT, NULL);
                }
            }
        }
        return pir_obj_get_custom_section(obj, g->section, false, is_w, is_nobits, is_tls);
    }
    if (g->seg == PIR_GSEG_TLS) {
        if (!pir_target_has_native_tls(target)) {
            return pir_obj_get_section(obj, all_zero ? PIR_SEC_BSS : PIR_SEC_DATA, NULL);
        }
        return pir_obj_get_section(obj, all_zero ? PIR_SEC_TBSS : PIR_SEC_TDATA, NULL);
    }
    if (g->seg == PIR_GSEG_RODATA) {
        if (has_reloc) {
            if (fmt == PIR_OBJ_ELF) {
                return pir_obj_get_custom_section(obj, ".data.rel.ro", false, true, false, false);
            }
            if (fmt == PIR_OBJ_MACHO) {
                return pir_obj_get_custom_section(obj, "__DATA_CONST,__const", false, true, false, false);
            }
            /* PE/COFF puts const items containing pointer relocations into writable data */
            return pir_obj_get_section(obj, PIR_SEC_DATA, NULL);
        }
        return pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
    }
    if (all_zero) {
        return pir_obj_get_section(obj, PIR_SEC_BSS, NULL);
    }
    return pir_obj_get_section(obj, PIR_SEC_DATA, NULL);
}

bool pir_obj_emit_globals(PirObj *obj, const PirModule *mod, const PirTargetSpec *target) {
    /* Weak undefined declarations */
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *fn = &mod->funcs.data[i];
        if (fn->linkage == PIR_LINK_EXTERN && fn->is_weak_extern) {
            pir_obj_mark_weak_undef(obj, fn->name);
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->linkage == PIR_LINK_EXTERN && g->is_weak_extern) {
            pir_obj_mark_weak_undef(obj, g->name);
        }
    }

    bool is_macho = pir_asm_is_macho(target);
    bool need_func_set = (target->ptr_bytes == 2u &&
                          (target->arch == PIR_ARCH_AVR || target->arch == PIR_ARCH_PIC24) &&
                          mod->globals.len > 0u);
    PirSymSet func_syms = { 0 };
    if (need_func_set) {
        obj_build_func_symset(mod, &func_syms);
    }
    const PirSymSet *func_syms_ptr = need_func_set ? &func_syms : NULL;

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
        bool all_zero = pir_global_is_all_zero(g);
        uint64_t sz   = obj_compute_global_bytes(mod, target, g);

        /* Darwin Mach-O TLS: __thread_data/__thread_bss backing + __thread_vars descriptor */
        if (is_macho && g->seg == PIR_GSEG_TLS) {
            char init_lbl[64];
            snprintf(init_lbl, sizeof(init_lbl), "l_pir_tlv_init_%u$tlv$init", i);
            uint32_t back_sec = pir_obj_get_section(obj, all_zero ? PIR_SEC_TBSS : PIR_SEC_TDATA, NULL);
            pir_obj_sec_align(obj, back_sec, al);
            uint64_t back_off = obj->secs[back_sec].len;
            uint32_t init_sym = pir_obj_define_sym(obj, init_lbl, true, back_sec, back_off, sz,
                                                   PIR_SYM_LOCAL, PIR_SYM_TLS);
            if (all_zero) {
                pir_obj_emit_zeros(obj, back_sec, sz);
            } else {
                obj_emit_global_items(obj, back_sec, mod, target, func_syms_ptr, g);
            }

            uint32_t tlv_sec = pir_obj_get_section(obj, PIR_SEC_TLV_VARS, NULL);
            pir_obj_sec_align(obj, tlv_sec, 8u);
            uint64_t tlv_off = obj->secs[tlv_sec].len;
            pir_obj_define_sym(obj, g->name, false, tlv_sec, tlv_off, 24u,
                               pir_obj_bind_from_linkage(g->linkage), PIR_SYM_TLS);
            uint32_t boot_sym = pir_obj_find_or_add_sym(obj, "_tlv_bootstrap", false);
            pir_obj_emit_u64_le(obj, tlv_sec, 0u);
            pir_obj_add_reloc(obj, tlv_sec, tlv_off + 0u, boot_sym, PIR_REL_ABS64, 0);
            pir_obj_emit_u64_le(obj, tlv_sec, 0u);
            pir_obj_emit_u64_le(obj, tlv_sec, 0u);
            pir_obj_add_reloc(obj, tlv_sec, tlv_off + 16u, init_sym, PIR_REL_ABS64, 0);
            continue;
        }

        bool has_rel = obj_global_has_reloc(g);
        uint32_t sec = obj_select_global_section(obj, target, g, has_rel, all_zero);
        pir_obj_sec_align(obj, sec, al);
        uint64_t off = obj->secs[sec].len;
        PirObjSymType stype = (g->seg == PIR_GSEG_TLS && pir_target_has_native_tls(target))
                              ? PIR_SYM_TLS : PIR_SYM_OBJECT;
        pir_obj_define_sym(obj, g->name, false, sec, off, sz, pir_obj_bind_from_linkage(g->linkage), stype);
        if (all_zero && obj->secs[sec].is_nobits) {
            pir_obj_emit_zeros(obj, sec, sz);
        } else {
            obj_emit_global_items(obj, sec, mod, target, func_syms_ptr, g);
        }
    }
    if (need_func_set) {
        pir_symset_destroy(&func_syms);
    }

    /* Symbol aliases (.set alias, target), resolved to a fixed point for forward/chained aliases. */
    if (mod->aliases.len > 0u) {
        bool *resolved = (bool *)calloc(mod->aliases.len, sizeof(bool));
        if (!resolved) abort();
        bool progress = true;
        for (uint32_t pass = 0u; pass < mod->aliases.len && progress; ++pass) {
            progress = false;
            for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
                if (resolved[i]) continue;
                const PirAlias *al = &mod->aliases.data[i];
                uint32_t tidx = obj_find_sym(obj, al->target, false);
                if (tidx == UINT32_MAX || !obj->syms[tidx].is_defined) continue;
                /* Snapshot target fields before pir_obj_define_sym (which may realloc obj->syms). */
                uint32_t      sec_idx   = obj->syms[tidx].sec_idx;
                uint64_t      offset    = obj->syms[tidx].offset;
                uint64_t      size      = obj->syms[tidx].size;
                PirObjSymType stype     = obj->syms[tidx].type;
                uint8_t       elf_other = obj->syms[tidx].elf_other;
                uint32_t aidx = pir_obj_define_sym(obj, al->name, false, sec_idx, offset, size,
                                                   pir_obj_bind_from_linkage(al->linkage), stype);
                pir_obj_set_sym_other(obj, aidx, elf_other);
                resolved[i] = true;
                progress = true;
            }
        }
        bool all_ok = true;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            if (!resolved[i]) {
                const PirAlias *al = &mod->aliases.data[i];
                fprintf(stderr,
                        "error: direct object emission cannot resolve alias '@%s' to undefined/extern target '@%s'\n",
                        al->name ? al->name : "", al->target ? al->target : "");
                all_ok = false;
            }
        }
        free(resolved);
        if (!all_ok) return false;
    }

    return true;
}

/* ---- Shared Section Bounds / Patch Helpers for ELF / Mach-O / COFF ---- */

bool pir_obj_sec_in_bounds(const PirObjSec *sec, const uint8_t *sec_data,
                           uint64_t off, uint64_t width) {
    if (!sec || !sec_data) return false;
    return off <= sec->len && width <= sec->len - off;
}

bool pir_obj_sec_read_u32(const PirObjSec *sec, const uint8_t *sec_data,
                          uint64_t off, bool be, uint32_t *out) {
    if (!out || !pir_obj_sec_in_bounds(sec, sec_data, off, 4u)) return false;
    *out = pir_buf_read_u32(sec_data + off, be);
    return true;
}

bool pir_obj_patch_sec_u16(const PirObjSec *sec, uint8_t *sec_data,
                           uint64_t off, uint16_t v, bool be) {
    if (!pir_obj_sec_in_bounds(sec, sec_data, off, 2u)) return false;
    pir_buf_patch_u16(sec_data + off, v, be);
    return true;
}

bool pir_obj_patch_sec_u32(const PirObjSec *sec, uint8_t *sec_data,
                           uint64_t off, uint32_t v, bool be) {
    if (!pir_obj_sec_in_bounds(sec, sec_data, off, 4u)) return false;
    pir_buf_patch_u32(sec_data + off, v, be);
    return true;
}

bool pir_obj_patch_sec_u64(const PirObjSec *sec, uint8_t *sec_data,
                           uint64_t off, uint64_t v, bool be) {
    if (!pir_obj_sec_in_bounds(sec, sec_data, off, 8u)) return false;
    pir_buf_patch_u64(sec_data + off, v, be);
    return true;
}

static bool obj_i64_add_checked(int64_t a, int64_t b, int64_t *out) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
    *out = a + b;
    return true;
}

static bool obj_i64_sub_checked(int64_t a, int64_t b, int64_t *out) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return false;
    *out = a - b;
    return true;
}

PirObjRel32Result pir_obj_resolve_rel32_sub(const PirObj *obj, uint32_t sec_idx,
                                            uint8_t *sec_data, const PirObjReloc *r,
                                            bool be, bool is_thumb, int64_t *out_addend) {
    if (!obj || !r || !out_addend || sec_idx >= obj->sec_len || r->sym_idx >= obj->sym_len) {
        return PIR_REL32_ERROR;
    }
    const PirObjSec *s = &obj->secs[sec_idx];
    if (r->sub_sym_idx == UINT32_MAX) {
        *out_addend = r->addend;
        return PIR_REL32_EMIT_PCREL;
    }
    if (r->sub_sym_idx >= obj->sym_len) {
        return PIR_REL32_ERROR;
    }
    if (r->sym_idx == r->sub_sym_idx) {
        if (r->addend < INT32_MIN || r->addend > INT32_MAX) {
            return PIR_REL32_ERROR;
        }
        if (!pir_obj_patch_sec_u32(s, sec_data, r->offset, (uint32_t)(int32_t)r->addend, be)) {
            return PIR_REL32_ERROR;
        }
        return PIR_REL32_RESOLVED;
    }
    const PirObjSym *a = &obj->syms[r->sym_idx];
    const PirObjSym *b = &obj->syms[r->sub_sym_idx];
    if (a->is_defined && b->is_defined && a->sec_idx == b->sec_idx &&
        a->bind != PIR_SYM_WEAK && b->bind != PIR_SYM_WEAK) {
        uint64_t a_val = a->offset | ((is_thumb && a->type == PIR_SYM_FUNC) ? 1u : 0u);
        uint64_t b_val = b->offset | ((is_thumb && b->type == PIR_SYM_FUNC) ? 1u : 0u);
        int64_t diff = 0, delta64 = 0;
        if (a_val > (uint64_t)INT64_MAX || b_val > (uint64_t)INT64_MAX ||
            !obj_i64_sub_checked((int64_t)a_val, (int64_t)b_val, &diff) ||
            !obj_i64_add_checked(diff, r->addend, &delta64) ||
            delta64 < INT32_MIN || delta64 > INT32_MAX) {
            return PIR_REL32_ERROR;
        }
        if (!pir_obj_patch_sec_u32(s, sec_data, r->offset, (uint32_t)(int32_t)delta64, be)) {
            return PIR_REL32_ERROR;
        }
        return PIR_REL32_RESOLVED;
    }
    if (!b->is_defined || b->sec_idx != sec_idx || b->bind == PIR_SYM_WEAK) {
        return PIR_REL32_ERROR;
    }
    uint64_t b_val = b->offset | ((is_thumb && b->type == PIR_SYM_FUNC) ? 1u : 0u);
    int64_t off_diff = 0, adj = 0;
    if (r->offset > (uint64_t)INT64_MAX || b_val > (uint64_t)INT64_MAX ||
        !obj_i64_sub_checked((int64_t)r->offset, (int64_t)b_val, &off_diff) ||
        !obj_i64_add_checked(r->addend, off_diff, &adj)) {
        return PIR_REL32_ERROR;
    }
    *out_addend = adj;
    return PIR_REL32_EMIT_PCREL;
}

bool pir_obj_has_sym_name(const PirObj *obj, const char *name) {
    if (!obj || !name) return false;
    return obj_find_sym(obj, name, false) != UINT32_MAX ||
           obj_find_sym(obj, name, true)  != UINT32_MAX;
}

uint8_t *pir_obj_sec_mutable(const PirObj *obj, uint8_t **sec_copies, uint32_t si) {
    if (!obj || !sec_copies || si >= obj->sec_len) return NULL;
    if (sec_copies[si]) return sec_copies[si];
    const PirObjSec *s = &obj->secs[si];
    if (s->len == 0u) return NULL;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)s->len);
    if (!buf) abort();
    if (!s->is_nobits && s->data) {
        memcpy(buf, s->data, (size_t)s->len);
    }
    sec_copies[si] = buf;
    return buf;
}

void pir_obj_free_section_clones(uint8_t **clones, uint32_t nsec) {
    if (!clones) return;
    for (uint32_t i = 0u; i < nsec; ++i) {
        free(clones[i]);
    }
    free(clones);
}

/* =========================================================================
 * Shared Direct-Object Emitter Base Helpers
 * ========================================================================= */

void pir_obj_std_emitter_setup(PirCodeEmitter *em, PirObjBaseCtx *base,
                               PirObj *obj, const PirTargetSpec *target,
                               bool (*emit_func)(PirCodeEmitter *, const PirModule *,
                                                 const MFunc *)) {
    base->obj    = obj;
    base->mod    = NULL;
    base->target = target;
    base->out    = NULL;
    em->ctx                = base;
    em->emit_module_header = pir_obj_std_emit_header;
    em->emit_function      = emit_func;
    em->emit_globals       = pir_obj_std_emit_globals;
    em->emit_module_footer = pir_obj_std_emit_footer;
}

bool pir_obj_std_emit_header(PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target) {
    PirObjBaseCtx *base = (PirObjBaseCtx *)em->ctx;
    if (base) {
        base->mod    = mod;
        base->target = target;
    }
    return true;
}

bool pir_obj_std_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    PirObjBaseCtx *base = (PirObjBaseCtx *)em->ctx;
    return pir_obj_emit_globals(base->obj, mod, target);
}

bool pir_obj_std_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target) {
    (void)em; (void)mod; (void)target;
    return true;
}

uint32_t pir_obj_begin_func_section(PirObj *obj, const PirFunction *fn,
                                    bool split_text_sections, uint32_t align) {
    uint32_t sec;
    if (fn && fn->section && fn->section[0] != '\0') {
        sec = pir_obj_get_custom_section(obj, fn->section, true, false, false, false);
    } else if (split_text_sections && fn && fn->name && fn->name[0] != '\0') {
        size_t nlen = strlen(fn->name);
        char stack_buf[256];
        char *buf = (nlen + 7u <= sizeof(stack_buf)) ? stack_buf : (char *)malloc(nlen + 7u);
        if (!buf) abort();
        memcpy(buf, ".text.", 6u);
        memcpy(buf + 6u, fn->name, nlen + 1u);
        sec = pir_obj_get_custom_section(obj, buf, true, false, false, false);
        if (buf != stack_buf) free(buf);
    } else {
        sec = pir_obj_get_section(obj, PIR_SEC_TEXT, NULL);
    }
    if (align > 1u) {
        pir_obj_sec_align(obj, sec, align);
    }
    return sec;
}

PirObjSecSnap pir_obj_snap_take(const PirObj *obj, uint32_t text_sec) {
    PirObjSecSnap snap;
    snap.text_sec       = text_sec;
    snap.text_len       = obj->secs[text_sec].len;
    snap.text_reloc_len = obj->secs[text_sec].reloc_len;
    snap.ro_sec         = UINT32_MAX;
    snap.ro_len         = 0u;
    snap.ro_reloc_len   = 0u;
    for (uint32_t si = 0u; si < obj->sec_len; ++si) {
        if (obj->secs[si].kind == PIR_SEC_RODATA) {
            snap.ro_sec       = si;
            snap.ro_len       = obj->secs[si].len;
            snap.ro_reloc_len = obj->secs[si].reloc_len;
            break;
        }
    }
    return snap;
}

void pir_obj_snap_restore(PirObj *obj, const PirObjSecSnap *snap) {
    if (snap->text_sec < obj->sec_len) {
        obj->secs[snap->text_sec].len       = snap->text_len;
        obj->secs[snap->text_sec].reloc_len = snap->text_reloc_len;
    }
    if (snap->ro_sec != UINT32_MAX && snap->ro_sec < obj->sec_len) {
        obj->secs[snap->ro_sec].len       = snap->ro_len;
        obj->secs[snap->ro_sec].reloc_len = snap->ro_reloc_len;
    } else {
        for (uint32_t si = 0u; si < obj->sec_len; ++si) {
            if (obj->secs[si].kind == PIR_SEC_RODATA) {
                obj->secs[si].len       = 0u;
                obj->secs[si].reloc_len = 0u;
                break;
            }
        }
    }
}

void pir_obj_fixup_push(PirObjFixupVec *v, uint32_t kind, uint32_t sec_idx,
                        uint64_t pos, uint32_t target, uint64_t aux) {
    if (v->len == v->cap) {
        uint32_t nc = v->cap ? (v->cap * 2u) : 32u;
        PirObjFixup *nf = (PirObjFixup *)realloc(v->data, (size_t)nc * sizeof(PirObjFixup));
        if (!nf) abort();
        v->data = nf;
        v->cap  = nc;
    }
    PirObjFixup *f = &v->data[v->len++];
    f->kind    = kind;
    f->sec_idx = sec_idx;
    f->pos     = pos;
    f->target  = target;
    f->aux     = aux;
}

void pir_obj_fixup_clear(PirObjFixupVec *v) {
    v->len = 0u;
}

void pir_obj_fixup_free(PirObjFixupVec *v) {
    free(v->data);
    v->data = NULL;
    v->len  = 0u;
    v->cap  = 0u;
}

static uint32_t obj_cpool_hash(uint64_t bits, uint8_t width, uint8_t elem_w) {
    uint64_t x = bits ^ (((uint64_t)width << 8u) | (uint64_t)elem_w);
    x ^= x >> 33u;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33u;
    return (uint32_t)x;
}

static void obj_cpool_rebuild_htab(PirObjConstPool *pool) {
    uint32_t ncap = 64u;
    while (ncap < pool->len * 2u + 2u) ncap <<= 1u;
    uint32_t *ht = (uint32_t *)calloc((size_t)ncap, sizeof(uint32_t));
    if (!ht) abort();
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0u; i < pool->len; ++i) {
        uint32_t pos = obj_cpool_hash(pool->data[i].bits, pool->data[i].width,
                                      pool->data[i].elem_w) & mask;
        while (ht[pos] != 0u) pos = (pos + 1u) & mask;
        ht[pos] = i + 1u;
    }
    free(pool->htab);
    pool->htab     = ht;
    pool->htab_cap = ncap;
    pool->htab_len = pool->len;
}

uint32_t pir_obj_const_pool_intern(PirObjConstPool *pool, PirObj *obj,
                                   uint64_t bits, uint8_t width, uint8_t elem_w) {
    if (elem_w == 0u) elem_w = (width <= 8u) ? width : 8u;
    if (elem_w == 4u) bits &= UINT64_C(0xFFFFFFFF);
    if (pool->len < pool->htab_len) {
        pool->htab_len = 0u;
    }

    uint32_t insert_slot = UINT32_MAX;
    if (pool->len > 16u) {
        if (pool->htab_len != pool->len || pool->htab_cap == 0u ||
            (pool->len + 1u) * 2u >= pool->htab_cap) {
            obj_cpool_rebuild_htab(pool);
        }
        uint32_t mask = pool->htab_cap - 1u;
        uint32_t pos  = obj_cpool_hash(bits, width, elem_w) & mask;
        while (pool->htab[pos] != 0u) {
            uint32_t idx = pool->htab[pos] - 1u;
            if (pool->data[idx].bits == bits &&
                pool->data[idx].width == width &&
                pool->data[idx].elem_w == elem_w) {
                return pool->data[idx].sym_idx;
            }
            pos = (pos + 1u) & mask;
        }
        insert_slot = pos;
    } else {
        for (uint32_t i = 0u; i < pool->len; ++i) {
            if (pool->data[i].bits == bits &&
                pool->data[i].width == width &&
                pool->data[i].elem_w == elem_w) {
                return pool->data[i].sym_idx;
            }
        }
    }

    if (pool->len == pool->cap) {
        uint32_t nc = pool->cap ? (pool->cap * 2u) : 16u;
        PirObjConstEntry *nd = (PirObjConstEntry *)realloc(
            pool->data, (size_t)nc * sizeof(PirObjConstEntry));
        if (!nd) abort();
        pool->data = nd;
        pool->cap  = nc;
    }

    uint32_t ro_sec = pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
    pir_obj_sec_align(obj, ro_sec, width);
    uint64_t off = obj->secs[ro_sec].len;
    uint32_t reps = (uint32_t)(width / elem_w);
    for (uint32_t r = 0u; r < reps; ++r) {
        if (elem_w == 4u) pir_obj_emit_u32(obj, ro_sec, (uint32_t)bits);
        else              pir_obj_emit_u64(obj, ro_sec, bits);
    }
    char cname[48];
    snprintf(cname, sizeof(cname), "l_pir_cp_%u", pool->seq++);
    uint32_t sym = pir_obj_define_sym(obj, cname, true, ro_sec, off, width,
                                      PIR_SYM_LOCAL, PIR_SYM_OBJECT);
    uint32_t id = pool->len++;
    pool->data[id].bits    = bits;
    pool->data[id].width   = width;
    pool->data[id].elem_w  = elem_w;
    pool->data[id].sym_idx = sym;
    if (insert_slot != UINT32_MAX) {
        pool->htab[insert_slot] = id + 1u;
        pool->htab_len          = pool->len;
    }
    return sym;
}

void pir_obj_const_pool_clear(PirObjConstPool *pool) {
    pool->len      = 0u;
    pool->htab_len = 0u;
}

void pir_obj_const_pool_free(PirObjConstPool *pool) {
    free(pool->data);
    free(pool->htab);
    pool->data     = NULL;
    pool->len      = 0u;
    pool->cap      = 0u;
    pool->htab     = NULL;
    pool->htab_cap = 0u;
    pool->htab_len = 0u;
}

bool pir_obj_write(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    switch (pir_asm_obj_format(target)) {
        case PIR_OBJ_ELF:   return pir_obj_write_elf(obj, target, output_path);
        case PIR_OBJ_MACHO: return pir_obj_write_macho(obj, target, output_path);
        case PIR_OBJ_COFF:  return pir_obj_write_coff(obj, target, output_path);
    }
    return false;
}
