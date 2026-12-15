/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "lower/lower.h"
#include "target/target.h"

static char *obj_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) abort();
    memcpy(p, s, n + 1u);
    return p;
}

static uint32_t obj_hash_str(const char *s, bool raw_name) {
    uint32_t h = 2166136261u ^ (raw_name ? 0x9E3779B9u : 0u);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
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

static const char *default_sec_name(PirObjSecKind kind) {
    switch (kind) {
        case PIR_SEC_TEXT:       return ".text";
        case PIR_SEC_RODATA:     return ".rodata";
        case PIR_SEC_DATA:       return ".data";
        case PIR_SEC_BSS:        return ".bss";
        case PIR_SEC_TDATA:      return ".tdata";
        case PIR_SEC_TBSS:       return ".tbss";
        case PIR_SEC_TLV_VARS:   return "__thread_vars";
        case PIR_SEC_INIT_ARRAY: return ".init_array";
        case PIR_SEC_FINI_ARRAY: return ".fini_array";
        case PIR_SEC_CUSTOM:     return ".custom";
    }
    return ".data";
}

static uint32_t obj_default_text_align(const PirObj *obj) {
    if (!obj || !obj->target) return 4u;
    switch ((unsigned)obj->target->arch) {
        case PIR_ARCH_I8051:
            return 1u;
        case PIR_ARCH_AVR:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_M68K:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_THUMB2:
            return 2u;
        default:
            return 4u;
    }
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
    s->kind  = kind;
    s->name  = obj_strdup(default_sec_name(kind));
    s->align = 1u;
    switch (kind) {
        case PIR_SEC_TEXT:
            s->is_exec = true;
            s->align   = obj_default_text_align(obj);
            break;
        case PIR_SEC_RODATA:
            s->align = 1u;
            break;
        case PIR_SEC_DATA:
        case PIR_SEC_TLV_VARS:
            s->is_write = true;
            s->align    = (kind == PIR_SEC_DATA) ? 1u : 8u;
            break;
        case PIR_SEC_INIT_ARRAY:
        case PIR_SEC_FINI_ARRAY:
            s->is_write = true;
            s->align    = (obj->target && obj->target->ptr_bytes > 0u) ? obj->target->ptr_bytes : 8u;
            break;
        case PIR_SEC_BSS:
            s->is_write  = true;
            s->is_nobits = true;
            s->align     = 1u;
            break;
        case PIR_SEC_TDATA:
            s->is_write = true;
            s->is_tls   = true;
            s->align    = 1u;
            break;
        case PIR_SEC_TBSS:
            s->is_write  = true;
            s->is_nobits = true;
            s->is_tls    = true;
            s->align     = 1u;
            break;
        case PIR_SEC_CUSTOM:
            s->is_write = true;
            break;
    }
    return idx;
}

static bool obj_canonical_sec_kind(const char *name, PirObjSecKind *out_kind) {
    if (strcmp(name, ".text") == 0)       { *out_kind = PIR_SEC_TEXT;       return true; }
    if (strcmp(name, ".rodata") == 0)     { *out_kind = PIR_SEC_RODATA;     return true; }
    if (strcmp(name, ".data") == 0)       { *out_kind = PIR_SEC_DATA;       return true; }
    if (strcmp(name, ".bss") == 0)        { *out_kind = PIR_SEC_BSS;        return true; }
    if (strcmp(name, ".tdata") == 0)      { *out_kind = PIR_SEC_TDATA;      return true; }
    if (strcmp(name, ".tbss") == 0)       { *out_kind = PIR_SEC_TBSS;       return true; }
    if (strcmp(name, ".init_array") == 0) { *out_kind = PIR_SEC_INIT_ARRAY; return true; }
    if (strcmp(name, ".fini_array") == 0) { *out_kind = PIR_SEC_FINI_ARRAY; return true; }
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
    } else if (s->is_exec && obj->target &&
               (obj->target->arch == PIR_ARCH_X86_64 || obj->target->arch == PIR_ARCH_I386)) {
        sec_reserve(s, pad);
        memset(s->data + s->len, 0x90, (size_t)pad);
        s->len += pad;
    } else if (s->is_exec && obj->target && obj->target->arch == PIR_ARCH_ARM64 &&
               (s->len & 3u) == 0u && (pad & 3u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 4u) {
            /* ARM64 NOP = 0xD503201F */
            s->data[s->len + i + 0u] = 0x1Fu;
            s->data[s->len + i + 1u] = 0x20u;
            s->data[s->len + i + 2u] = 0x03u;
            s->data[s->len + i + 3u] = 0xD5u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target &&
               (obj->target->arch == PIR_ARCH_RV32 || obj->target->arch == PIR_ARCH_RV64) &&
               (s->len & 3u) == 0u && (pad & 3u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 4u) {
            /* RISC-V NOP (addi x0, x0, 0) = 0x00000013 */
            s->data[s->len + i + 0u] = 0x13u;
            s->data[s->len + i + 1u] = 0x00u;
            s->data[s->len + i + 2u] = 0x00u;
            s->data[s->len + i + 3u] = 0x00u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target && obj->target->arch == PIR_ARCH_LOONGARCH64 &&
               (s->len & 3u) == 0u && (pad & 3u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 4u) {
            /* LoongArch NOP (andi r0, r0, 0) = 0x03400000 */
            s->data[s->len + i + 0u] = 0x00u;
            s->data[s->len + i + 1u] = 0x00u;
            s->data[s->len + i + 2u] = 0x40u;
            s->data[s->len + i + 3u] = 0x03u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target &&
               (obj->target->arch == PIR_ARCH_PPC32 || obj->target->arch == PIR_ARCH_PPC64) &&
               (s->len & 3u) == 0u && (pad & 3u) == 0u) {
        sec_reserve(s, pad);
        bool be = obj->target->is_big_endian;
        for (uint64_t i = 0u; i < pad; i += 4u) {
            /* PowerPC NOP (ori 0,0,0) = 0x60000000 */
            s->data[s->len + i + 0u] = be ? 0x60u : 0x00u;
            s->data[s->len + i + 1u] = 0x00u;
            s->data[s->len + i + 2u] = 0x00u;
            s->data[s->len + i + 3u] = be ? 0x00u : 0x60u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target &&
               (obj->target->arch == PIR_ARCH_SPARC32 || obj->target->arch == PIR_ARCH_SPARC64) &&
               (s->len & 3u) == 0u && (pad & 3u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 4u) {
            /* SPARC NOP (sethi 0, %g0) = 0x01000000 BE */
            s->data[s->len + i + 0u] = 0x01u;
            s->data[s->len + i + 1u] = 0x00u;
            s->data[s->len + i + 2u] = 0x00u;
            s->data[s->len + i + 3u] = 0x00u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target && obj->target->arch == PIR_ARCH_ARM32 &&
               (s->len & 3u) == 0u && (pad & 3u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 4u) {
            /* ARM32 NOP (mov r0, r0) = 0xE1A00000 LE */
            s->data[s->len + i + 0u] = 0x00u;
            s->data[s->len + i + 1u] = 0x00u;
            s->data[s->len + i + 2u] = 0xA0u;
            s->data[s->len + i + 3u] = 0xE1u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target &&
               (obj->target->arch == PIR_ARCH_THUMB2 || obj->target->arch == PIR_ARCH_THUMB1) &&
               (s->len & 1u) == 0u && (pad & 1u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 2u) {
            /* Thumb NOP = 0xBF00 (T2) / 0x46C0 (T1 mov r8, r8) */
            uint16_t nop = (obj->target->arch == PIR_ARCH_THUMB1) ? 0x46C0u : 0xBF00u;
            s->data[s->len + i + 0u] = (uint8_t)(nop & 0xFFu);
            s->data[s->len + i + 1u] = (uint8_t)(nop >> 8u);
        }
        s->len += pad;
    } else if (s->is_exec && obj->target && obj->target->arch == PIR_ARCH_S390X &&
               (s->len & 1u) == 0u && (pad & 1u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 2u) {
            /* s390x NOPR 0 = 0x0700 BE */
            s->data[s->len + i + 0u] = 0x07u;
            s->data[s->len + i + 1u] = 0x00u;
        }
        s->len += pad;
    } else if (s->is_exec && obj->target && obj->target->arch == PIR_ARCH_M68K &&
               (s->len & 1u) == 0u && (pad & 1u) == 0u) {
        sec_reserve(s, pad);
        for (uint64_t i = 0u; i < pad; i += 2u) {
            /* m68k NOP = 0x4E71 BE */
            s->data[s->len + i + 0u] = 0x4Eu;
            s->data[s->len + i + 1u] = 0x71u;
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

static void obj_patch_u64(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint64_t v, bool be) {
    if (sec_idx >= obj->sec_len || obj->secs[sec_idx].is_nobits ||
        !pir_obj_patch_sec_u64(&obj->secs[sec_idx], obj->secs[sec_idx].data, offset, v, be)) {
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

void pir_obj_patch_u64_le(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint64_t v) {
    obj_patch_u64(obj, sec_idx, offset, v, false);
}

void pir_obj_patch_u64_be(PirObj *obj, uint32_t sec_idx, uint64_t offset, uint64_t v) {
    obj_patch_u64(obj, sec_idx, offset, v, true);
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
        uint32_t slot = obj_hash_str(obj->syms[i].name, eff_raw) & mask;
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
    uint32_t slot = obj_hash_str(name, eff_raw) & mask;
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
    uint32_t slot = obj_hash_str(name, eff_raw) & mask;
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

static PirObjSymBind linkage_to_bind(PirLinkage l) {
    switch (l) {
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
    if (!mod || !name) return false;
    const char *cur = name;
    for (uint32_t depth = 0u; depth <= 16u; ++depth) {
        for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
            if (mod->funcs.data[i].name && strcmp(mod->funcs.data[i].name, cur) == 0) {
                return true;
            }
        }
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

static void obj_emit_ptr_reloc(PirObj *obj, uint32_t sec_idx, const PirModule *mod,
                               const PirTargetSpec *target, const char *sym_name,
                               int64_t sym_offset) {
    uint64_t off = obj->secs[sec_idx].len;
    uint32_t sym = pir_obj_find_or_add_sym(obj, sym_name, false);
    if (target->ptr_bytes == 8u) {
        pir_obj_emit_u64(obj, sec_idx, 0u);
        pir_obj_add_reloc(obj, sec_idx, off, sym, PIR_REL_ABS64, sym_offset);
    } else if (target->ptr_bytes == 2u) {
        pir_obj_emit_u16(obj, sec_idx, 0u);
        PirObjRelocKind rk = (target->arch == PIR_ARCH_AVR && pir_obj_mod_is_func_sym(mod, sym_name))
                             ? PIR_REL_ABS16_PM : PIR_REL_ABS16;
        pir_obj_add_reloc(obj, sec_idx, off, sym, rk, sym_offset);
    } else {
        pir_obj_emit_u32(obj, sec_idx, 0u);
        pir_obj_add_reloc(obj, sec_idx, off, sym, PIR_REL_ABS32, sym_offset);
    }
}

static void obj_emit_scalar_item(PirObj *obj, uint32_t sec_idx, const PirModule *mod,
                                 const PirTargetSpec *target,
                                 PirScalarType sc, uint64_t sz, const PirGlobalItem *gi) {
    if (gi->kind == PIR_GITEM_INT) {
        if (sc == PIR_SCALAR_F16) {
            double dv = gi->int_neg ? -(double)gi->int_lo : (double)gi->int_lo;
            uint64_t db = 0u;
            memcpy(&db, &dv, 8u);
            pir_obj_emit_u16(obj, sec_idx, pir_f64_to_f16_bits(db));
        } else if (sc == PIR_SCALAR_F32) {
            float fv = gi->int_neg ? -(float)gi->int_lo : (float)gi->int_lo;
            uint32_t fb = 0u;
            memcpy(&fb, &fv, 4u);
            pir_obj_emit_u32(obj, sec_idx, fb);
        } else if (sc == PIR_SCALAR_F64) {
            double dv = gi->int_neg ? -(double)gi->int_lo : (double)gi->int_lo;
            uint64_t db = 0u;
            memcpy(&db, &dv, 8u);
            pir_obj_emit_u64(obj, sec_idx, db);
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
        if (sz == 2u)      pir_obj_emit_u16(obj, sec_idx, (uint16_t)(gi->float_bits & 0xFFFFu));
        else if (sz == 4u) pir_obj_emit_u32(obj, sec_idx, (uint32_t)(gi->float_bits & 0xFFFFFFFFu));
        else               pir_obj_emit_u64(obj, sec_idx, gi->float_bits);
    } else if (gi->kind == PIR_GITEM_RELOC) {
        obj_emit_ptr_reloc(obj, sec_idx, mod, target, gi->sym_name, gi->sym_offset);
    } else if (gi->kind == PIR_GITEM_ZERO) {
        pir_obj_emit_zeros(obj, sec_idx, gi->len > 0u ? gi->len : sz);
    }
}

static void obj_emit_global_items(PirObj *obj, uint32_t sec_idx,
                                  const PirModule *mod, const PirTargetSpec *target,
                                  const PirGlobal *g) {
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
                obj_emit_scalar_item(obj, sec_idx, mod, target, elem, esz, &g->items[l]);
            } else {
                pir_obj_emit_zeros(obj, sec_idx, esz);
            }
        }
        return;
    }
    if (g->has_type && g->type.kind == PIR_TYPE_SCALAR && g->item_count == 1u) {
        PirTypeLayout ly = pir_type_layout(mod, target, g->type);
        obj_emit_scalar_item(obj, sec_idx, mod, target, g->type.u.scalar, ly.size, &g->items[0]);
        return;
    }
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
                    obj_emit_scalar_item(obj, sec_idx, mod, target, gi->item_scalar, sz, gi);
                } else {
                    uint8_t b = (uint8_t)(gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo);
                    pir_obj_emit_u8(obj, sec_idx, b);
                }
                break;
            case PIR_GITEM_FLOAT:
                if (gi->item_scalar != PIR_SCALAR_VOID) {
                    uint64_t sz = pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u;
                    obj_emit_scalar_item(obj, sec_idx, mod, target, gi->item_scalar, sz, gi);
                } else {
                    pir_obj_emit_u64(obj, sec_idx, gi->float_bits);
                }
                break;
            case PIR_GITEM_RELOC:
                obj_emit_ptr_reloc(obj, sec_idx, mod, target, gi->sym_name, gi->sym_offset);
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
                obj_emit_global_items(obj, back_sec, mod, target, g);
            }

            uint32_t tlv_sec = pir_obj_get_section(obj, PIR_SEC_TLV_VARS, NULL);
            pir_obj_sec_align(obj, tlv_sec, 8u);
            uint64_t tlv_off = obj->secs[tlv_sec].len;
            pir_obj_define_sym(obj, g->name, false, tlv_sec, tlv_off, 24u,
                               linkage_to_bind(g->linkage), PIR_SYM_TLS);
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
        pir_obj_define_sym(obj, g->name, false, sec, off, sz, linkage_to_bind(g->linkage), stype);
        if (all_zero && obj->secs[sec].is_nobits) {
            pir_obj_emit_zeros(obj, sec, sz);
        } else {
            obj_emit_global_items(obj, sec, mod, target, g);
        }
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
                                                   linkage_to_bind(al->linkage), stype);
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

/* ---- Shared Serialization & File I/O Helpers for ELF / Mach-O / COFF ---- */

void pir_bb_reserve(PirByteBuf *b, size_t extra) {
    size_t need = b->len + extra;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 512u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

void pir_bb_append(PirByteBuf *b, const void *src, size_t n) {
    if (n == 0u) return;
    pir_bb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

void pir_bb_zeros(PirByteBuf *b, size_t n) {
    if (n == 0u) return;
    pir_bb_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}

void pir_bb_u8(PirByteBuf *b, uint8_t v) {
    pir_bb_append(b, &v, 1u);
}

void pir_bb_u16(PirByteBuf *b, uint16_t v, bool be) {
    uint8_t p[2];
    pir_buf_patch_u16(p, v, be);
    pir_bb_append(b, p, 2u);
}

void pir_bb_u32(PirByteBuf *b, uint32_t v, bool be) {
    uint8_t p[4];
    pir_buf_patch_u32(p, v, be);
    pir_bb_append(b, p, 4u);
}

void pir_bb_u64(PirByteBuf *b, uint64_t v, bool be) {
    uint8_t p[8];
    pir_buf_patch_u64(p, v, be);
    pir_bb_append(b, p, 8u);
}

void pir_bb_u16_le(PirByteBuf *b, uint16_t v) { pir_bb_u16(b, v, false); }
void pir_bb_u32_le(PirByteBuf *b, uint32_t v) { pir_bb_u32(b, v, false); }
void pir_bb_u64_le(PirByteBuf *b, uint64_t v) { pir_bb_u64(b, v, false); }

void pir_bb_align(PirByteBuf *b, size_t al) {
    if (al <= 1u) return;
    size_t rem = b->len & (al - 1u);
    if (rem != 0u) pir_bb_zeros(b, al - rem);
}

void pir_bb_fixed16(PirByteBuf *b, const char *s) {
    char tmp[16];
    memset(tmp, 0, sizeof(tmp));
    size_t n = strlen(s);
    if (n > 16u) n = 16u;
    memcpy(tmp, s, n);
    pir_bb_append(b, tmp, 16u);
}

uint32_t pir_buf_read_u32(const uint8_t *src, bool be) {
    if (be) {
        return ((uint32_t)src[0] << 24u) | ((uint32_t)src[1] << 16u)
             | ((uint32_t)src[2] << 8u)  | (uint32_t)src[3];
    }
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8u)
         | ((uint32_t)src[2] << 16u) | ((uint32_t)src[3] << 24u);
}

void pir_buf_patch_u16(uint8_t *dst, uint16_t v, bool be) {
    if (be) {
        dst[0] = (uint8_t)((v >> 8u) & 0xFFu);
        dst[1] = (uint8_t)(v & 0xFFu);
    } else {
        dst[0] = (uint8_t)(v & 0xFFu);
        dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    }
}

void pir_buf_patch_u32(uint8_t *dst, uint32_t v, bool be) {
    if (be) {
        dst[0] = (uint8_t)((v >> 24u) & 0xFFu);
        dst[1] = (uint8_t)((v >> 16u) & 0xFFu);
        dst[2] = (uint8_t)((v >> 8u) & 0xFFu);
        dst[3] = (uint8_t)(v & 0xFFu);
    } else {
        dst[0] = (uint8_t)(v & 0xFFu);
        dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
        dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
        dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
    }
}

void pir_buf_patch_u64(uint8_t *dst, uint64_t v, bool be) {
    if (be) {
        pir_buf_patch_u32(dst,      (uint32_t)(v >> 32u), true);
        pir_buf_patch_u32(dst + 4u, (uint32_t)(v & 0xFFFFFFFFu), true);
    } else {
        pir_buf_patch_u32(dst,      (uint32_t)(v & 0xFFFFFFFFu), false);
        pir_buf_patch_u32(dst + 4u, (uint32_t)(v >> 32u), false);
    }
}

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

uint8_t **pir_obj_clone_sections(const PirObj *obj, const bool *override_nobits) {
    uint32_t nsec = obj->sec_len;
    uint8_t **clones = (uint8_t **)calloc(nsec + 1u, sizeof(uint8_t *));
    if (!clones) abort();
    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        bool nobits = override_nobits ? override_nobits[i] : s->is_nobits;
        if (!nobits && s->len > 0u) {
            clones[i] = (uint8_t *)calloc(1u, (size_t)s->len);
            if (!clones[i]) abort();
            if (!s->is_nobits && s->data) {
                memcpy(clones[i], s->data, (size_t)s->len);
            }
        }
    }
    return clones;
}

void pir_obj_free_section_clones(uint8_t **clones, uint32_t nsec) {
    if (!clones) return;
    for (uint32_t i = 0u; i < nsec; ++i) {
        free(clones[i]);
    }
    free(clones);
}

bool pir_obj_write_file(const char *path, const uint8_t *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    bool ok = (len == 0u || fwrite(data, 1u, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    return ok;
}

bool pir_obj_write(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    switch (pir_asm_obj_format(target)) {
        case PIR_OBJ_ELF:   return pir_obj_write_elf(obj, target, output_path);
        case PIR_OBJ_MACHO: return pir_obj_write_macho(obj, target, output_path);
        case PIR_OBJ_COFF:  return pir_obj_write_coff(obj, target, output_path);
    }
    return false;
}
