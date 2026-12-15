/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Regression & unit tests for Fix A3a (src/obj):
 * - Bounds-checked section read/patch helpers & integer-overflow safety
 * - Mach-O ARM64_RELOC_ADDEND 24-bit signed range validation & SUBTRACTOR a->is_defined check
 * - COFF nsec <= 0xFEFF limit, weak_anchor collision avoidance, long section name strtab ordering,
 *   and ARM64 addend range/alignment/support validation
 * - ELF32 SHT_REL in-place addend bounds/overflow checking & shared REL32 subtraction resolver
 */

#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj.h"
#include "target/target.h"

static uint8_t *read_all_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    assert(buf != NULL);
    if (sz > 0 && fread(buf, 1u, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static uint16_t rd16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static void test_sec_patch_bounds(void) {
    uint8_t buf[12];
    memset(buf, 0xAA, sizeof(buf));
    PirObjSec sec;
    memset(&sec, 0, sizeof(sec));
    sec.len = sizeof(buf);

    /* Valid LE/BE writes and reads */
    assert(pir_obj_patch_sec_u16(&sec, buf, 0u, 0x1234u, false));
    assert(buf[0] == 0x34u && buf[1] == 0x12u);
    assert(pir_obj_patch_sec_u16(&sec, buf, 10u, 0xABCDu, true));
    assert(buf[10] == 0xABu && buf[11] == 0xCDu);

    assert(pir_obj_patch_sec_u32(&sec, buf, 2u, 0x11223344u, false));
    uint32_t v = 0u;
    assert(pir_obj_sec_read_u32(&sec, buf, 2u, false, &v) && v == 0x11223344u);
    assert(pir_obj_patch_sec_u32(&sec, buf, 2u, 0x55667788u, true));
    assert(pir_obj_sec_read_u32(&sec, buf, 2u, true, &v) && v == 0x55667788u);

    assert(pir_obj_patch_sec_u64(&sec, buf, 4u, UINT64_C(0x0102030405060708), false));
    assert(buf[4] == 0x08u && buf[11] == 0x01u);
    assert(pir_obj_patch_sec_u64(&sec, buf, 4u, UINT64_C(0x0102030405060708), true));
    assert(buf[4] == 0x01u && buf[11] == 0x08u);

    /* OOB & overflow rejections */
    assert(!pir_obj_patch_sec_u16(&sec, buf, 11u, 0u, false));
    assert(!pir_obj_patch_sec_u32(&sec, buf, 9u, 0u, false));
    assert(!pir_obj_patch_sec_u64(&sec, buf, 5u, 0u, false));
    assert(!pir_obj_patch_sec_u32(&sec, buf, UINT64_MAX, 0u, false));
    assert(!pir_obj_patch_sec_u32(&sec, buf, UINT64_MAX - 2u, 0u, false));
    assert(!pir_obj_patch_sec_u64(&sec, buf, UINT64_MAX - 4u, 0u, true));
    assert(!pir_obj_patch_sec_u32(&sec, NULL, 0u, 0u, false));
    assert(!pir_obj_patch_sec_u32(NULL, buf, 0u, 0u, false));
    assert(!pir_obj_sec_read_u32(&sec, buf, 9u, false, &v));
    assert(!pir_obj_sec_read_u32(&sec, buf, 0u, false, NULL));
}

static PirTargetSpec must_target(const char *triple) {
    PirTargetSpec t;
    bool ok = pir_target_from_triple(triple, &t);
    assert(ok);
    return t;
}

static void make_tmp_path(char *buf, size_t cap, const char *name) {
    const char *td = getenv("TMPDIR");
    if (!td || td[0] == '\0') td = "/tmp";
    size_t dlen = strlen(td);
    while (dlen > 1u && td[dlen - 1u] == '/') dlen--;
    int n = snprintf(buf, cap, "%.*s/%s", (int)dlen, td, name);
    assert(n > 0 && (size_t)n < cap);
}

static void test_macho_arm64_addend_and_subtractor(void) {
    PirTargetSpec t_a64_s = must_target("aarch64-apple-darwin");
    PirTargetSpec t_x64_s = must_target("x86_64-apple-darwin");
    const PirTargetSpec *t_a64 = &t_a64_s;
    const PirTargetSpec *t_x64 = &t_x64_s;
    char out_path[512];
    make_tmp_path(out_path, sizeof(out_path), "audit_a3a_macho.o");

    /* 1. Valid ARM64_RELOC_ADDEND boundaries: +0x7FFFFF and -0x800000 */
    {
        PirObj obj;
        pir_obj_init(&obj, t_a64);
        uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
        uint32_t sym  = pir_obj_define_sym(&obj, "fn", false, text, 0u, 16u, PIR_SYM_GLOBAL, PIR_SYM_FUNC);
        pir_obj_emit_u32_le(&obj, text, 0x90000000u);
        pir_obj_emit_u32_le(&obj, text, 0x91000000u);
        pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_ADR_PREL_PG21, 0x7FFFFF);
        pir_obj_add_reloc(&obj, text, 4u, sym, PIR_REL_A64_ADD_LO12, -0x800000);
        assert(pir_obj_write_macho(&obj, t_a64, out_path));
        pir_obj_destroy(&obj);
    }

    /* 2. Out-of-range ARM64_RELOC_ADDEND: +0x800000 and -0x800001 must fail */
    {
        int64_t bad_addends[3] = { 0x800000, -0x800001, INT64_C(0x1000000) };
        for (size_t i = 0u; i < 3u; ++i) {
            PirObj obj;
            pir_obj_init(&obj, t_a64);
            uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
            uint32_t sym  = pir_obj_define_sym(&obj, "fn", false, text, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_FUNC);
            pir_obj_emit_u32_le(&obj, text, 0x90000000u);
            pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_ADR_PREL_PG21, bad_addends[i]);
            assert(!pir_obj_write_macho(&obj, t_a64, out_path));
            pir_obj_destroy(&obj);
        }
    }

    /* 3. Non-zero addend on ARM64 BRANCH26 must fail */
    {
        PirObj obj;
        pir_obj_init(&obj, t_a64);
        uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext_fn", false);
        pir_obj_emit_u32_le(&obj, text, 0x94000000u);
        pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_CALL26, 4);
        assert(!pir_obj_write_macho(&obj, t_a64, out_path));
        pir_obj_destroy(&obj);
    }

    /* 4. SUBTRACTOR requires BOTH a->is_defined and b->is_defined (ARM64 and x86-64) */
    for (int arch_i = 0; arch_i < 2; ++arch_i) {
        const PirTargetSpec *t = (arch_i == 0) ? t_a64 : t_x64;

        /* a undefined, b defined -> MUST FAIL */
        {
            PirObj obj;
            pir_obj_init(&obj, t);
            uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
            uint32_t a = pir_obj_find_or_add_sym(&obj, "undef_a", false);
            uint32_t b = pir_obj_define_sym(&obj, "def_b", false, data, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
            pir_obj_emit_u32_le(&obj, data, 0u);
            pir_obj_add_reloc_sub(&obj, data, 0u, a, b, PIR_REL_REL32, 0);
            assert(!pir_obj_write_macho(&obj, t, out_path));
            pir_obj_destroy(&obj);
        }

        /* a defined, b defined -> succeeds */
        {
            PirObj obj;
            pir_obj_init(&obj, t);
            uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
            uint32_t a = pir_obj_define_sym(&obj, "def_a", false, data, 4u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
            uint32_t b = pir_obj_define_sym(&obj, "def_b", false, data, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
            pir_obj_emit_u32_le(&obj, data, 0u);
            pir_obj_emit_u32_le(&obj, data, 0u);
            pir_obj_add_reloc_sub(&obj, data, 0u, a, b, PIR_REL_REL32, 0);
            assert(pir_obj_write_macho(&obj, t, out_path));
            pir_obj_destroy(&obj);
        }

        /* OOB ABS64 / ABS32 -> MUST FAIL */
        {
            PirObj obj;
            pir_obj_init(&obj, t);
            uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
            uint32_t sym  = pir_obj_define_sym(&obj, "g", false, data, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
            pir_obj_emit_u32_le(&obj, data, 0u);
            pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS64, 0); /* only 4 bytes in section */
            assert(!pir_obj_write_macho(&obj, t, out_path));
            pir_obj_destroy(&obj);
        }
    }

    /* 5. x86-64 OOB PC32 -> MUST FAIL */
    {
        PirObj obj;
        pir_obj_init(&obj, t_x64);
        uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u16_le(&obj, text, 0x9090u);
        pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_X64_PC32, 0);
        assert(!pir_obj_write_macho(&obj, t_x64, out_path));
        pir_obj_destroy(&obj);
    }

    remove(out_path);
}

static void coff_extract_sym_name(const uint8_t *raw, size_t raw_len, uint32_t strtab_off,
                                  const uint8_t *se, char *out, size_t out_cap) {
    uint32_t z = rd32_le(se);
    if (z != 0u) {
        size_t n = 0u;
        while (n < 8u && se[n] != 0u) n++;
        if (n >= out_cap) n = out_cap - 1u;
        memcpy(out, se, n);
        out[n] = '\0';
    } else {
        uint32_t soff = rd32_le(se + 4u);
        assert((size_t)strtab_off + (size_t)soff < raw_len);
        snprintf(out, out_cap, "%s", (const char *)(raw + strtab_off + soff));
    }
}

static void test_coff_fixes(void) {
    PirTargetSpec t_a64_s = must_target("aarch64-pc-windows-msvc");
    PirTargetSpec t_x64_s = must_target("x86_64-pc-windows-msvc");
    const PirTargetSpec *t_a64 = &t_a64_s;
    const PirTargetSpec *t_x64 = &t_x64_s;
    char out_path[512];
    make_tmp_path(out_path, sizeof(out_path), "audit_a3a_coff.obj");

    /* 1. COFF nsec > 0xFEFF must be rejected cleanly */
    {
        PirObj obj;
        pir_obj_init(&obj, t_x64);
        obj.sec_len = 0xFF00u; /* synthetic limit check; restored before destroy */
        assert(!pir_obj_write_coff(&obj, t_x64, out_path));
        obj.sec_len = 0xFFFFu;
        assert(!pir_obj_write_coff(&obj, t_x64, out_path));
        obj.sec_len = 0u;
        pir_obj_destroy(&obj);
    }

    /* 2. Long section name ordering in strtab (must precede symbol names!) */
    {
        PirObj obj;
        pir_obj_init(&obj, t_x64);
        uint32_t lsec = pir_obj_get_custom_section(&obj, ".very_long_custom_sec_name",
                                                   false, true, false, false);
        pir_obj_emit_u32_le(&obj, lsec, 0x12345678u);
        /* Add many long symbols so if section names were appended after symbols, offset would be large */
        for (uint32_t i = 0u; i < 64u; ++i) {
            char sname[64];
            snprintf(sname, sizeof(sname), "very_long_symbol_name_padding_%03u", i);
            pir_obj_define_sym(&obj, sname, false, lsec, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
        }
        assert(pir_obj_write_coff(&obj, t_x64, out_path));
        size_t flen = 0u;
        uint8_t *raw = read_all_file(out_path, &flen);
        assert(raw != NULL && flen >= 60u);
        assert(rd16_le(raw) == 0x8664u && rd16_le(raw + 2u) == 1u);
        uint32_t sym_off = rd32_le(raw + 8u);
        uint32_t nsym    = rd32_le(raw + 12u);
        uint32_t str_off = sym_off + nsym * 18u;
        assert(str_off + 4u <= flen);
        /* Section header 0 starts at offset 20; its Name[8] must be "/4" */
        char shname[9];
        memcpy(shname, raw + 20u, 8u);
        shname[8] = '\0';
        assert(strcmp(shname, "/4") == 0);
        assert(strcmp((const char *)(raw + str_off + 4u), ".very_long_custom_sec_name") == 0);
        free(raw);
        pir_obj_destroy(&obj);
    }

    /* 3. weak_anchor collision avoidance (user collision + multiple weaks + no strong global) */
    {
        PirObj obj;
        pir_obj_init(&obj, t_x64);
        uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
        pir_obj_emit_u64_le(&obj, data, 0u);
        pir_obj_emit_u64_le(&obj, data, 0u);
        /* Strong anchor "anchor_fn" plus a user symbol deliberately matching ".weak.w1.default.anchor_fn.0" */
        pir_obj_define_sym(&obj, "anchor_fn", false, data, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
        pir_obj_define_sym(&obj, ".weak.w1.default.anchor_fn.0", false, data, 0u, 4u,
                           PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
        pir_obj_define_sym(&obj, "w1", false, data, 4u, 4u, PIR_SYM_WEAK, PIR_SYM_OBJECT);
        pir_obj_mark_weak_undef(&obj, "w2");
        assert(pir_obj_write_coff(&obj, t_x64, out_path));

        size_t flen = 0u;
        uint8_t *raw = read_all_file(out_path, &flen);
        assert(raw != NULL);
        uint32_t sym_off = rd32_le(raw + 8u);
        uint32_t nsym    = rd32_le(raw + 12u);
        uint32_t str_off = sym_off + nsym * 18u;

        /* Verify NO duplicate external symbol names exist in the emitted COFF symbol table */
        char names[32][128];
        uint32_t n_ext = 0u;
        for (uint32_t i = 0u; i < nsym; ++i) {
            const uint8_t *se = raw + sym_off + (size_t)i * 18u;
            uint8_t scls = se[16];
            uint8_t naux = se[17];
            if (scls == 2u) { /* IMAGE_SYM_CLASS_EXTERNAL */
                assert(n_ext < 32u);
                coff_extract_sym_name(raw, flen, str_off, se, names[n_ext], sizeof(names[n_ext]));
                for (uint32_t j = 0u; j < n_ext; ++j) {
                    assert(strcmp(names[j], names[n_ext]) != 0);
                }
                n_ext++;
            }
            i += naux;
        }
        assert(n_ext == 4u); /* anchor_fn, colliding user sym, w1 default, w2 default */
        free(raw);
        pir_obj_destroy(&obj);
    }

    /* 4. Two weak-only objects with different paths must get distinct fallback weak anchors */
    {
        char p1[512], p2[512];
        make_tmp_path(p1, sizeof(p1), "audit_a3a_weak1.obj");
        make_tmp_path(p2, sizeof(p2), "audit_a3a_weak2.obj");
        PirObj o1, o2;
        pir_obj_init(&o1, t_x64);
        pir_obj_init(&o2, t_x64);
        pir_obj_mark_weak_undef(&o1, "w_only");
        pir_obj_mark_weak_undef(&o2, "w_only");
        assert(pir_obj_write_coff(&o1, t_x64, p1));
        assert(pir_obj_write_coff(&o2, t_x64, p2));

        size_t l1 = 0u, l2 = 0u;
        uint8_t *r1 = read_all_file(p1, &l1);
        uint8_t *r2 = read_all_file(p2, &l2);
        assert(r1 != NULL && r2 != NULL);
        char d1[128], d2[128];
        uint32_t so1 = rd32_le(r1 + 8u), ns1 = rd32_le(r1 + 12u);
        uint32_t so2 = rd32_le(r2 + 8u), ns2 = rd32_le(r2 + 12u);
        assert(ns1 == 3u && ns2 == 3u);
        coff_extract_sym_name(r1, l1, so1 + ns1 * 18u, r1 + so1 + 2u * 18u, d1, sizeof(d1));
        coff_extract_sym_name(r2, l2, so2 + ns2 * 18u, r2 + so2 + 2u * 18u, d2, sizeof(d2));
        assert(strcmp(d1, d2) != 0);
        free(r1);
        free(r2);
        remove(p1);
        remove(p2);
        pir_obj_destroy(&o1);
        pir_obj_destroy(&o2);
    }

    /* 5. COFF ARM64 addend encoding & validation */
    {
        /* Valid in-range addends on ADRP, ADD, LDST32 (aligned 4), LDST64 (aligned 8) */
        PirObj obj;
        pir_obj_init(&obj, t_a64);
        uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
        uint32_t sym  = pir_obj_define_sym(&obj, "fn", false, text, 0u, 16u, PIR_SYM_GLOBAL, PIR_SYM_FUNC);
        pir_obj_emit_u32_le(&obj, text, 0x90000000u); /* adrp x0, ... */
        pir_obj_emit_u32_le(&obj, text, 0x91000000u); /* add  x0, x0, #0 */
        pir_obj_emit_u32_le(&obj, text, 0xB9400000u); /* ldr  w0, [x0, #0] */
        pir_obj_emit_u32_le(&obj, text, 0xF9400000u); /* ldr  x0, [x0, #0] */
        pir_obj_add_reloc(&obj, text, 0u,  sym, PIR_REL_A64_ADR_PREL_PG21, 0x1008);
        pir_obj_add_reloc(&obj, text, 4u,  sym, PIR_REL_A64_ADD_LO12,      0x1008);
        pir_obj_add_reloc(&obj, text, 8u,  sym, PIR_REL_A64_LDST32_LO12,   12);
        pir_obj_add_reloc(&obj, text, 12u, sym, PIR_REL_A64_LDST64_LO12,   16);
        assert(pir_obj_write_coff(&obj, t_a64, out_path));
        size_t flen = 0u;
        uint8_t *raw = read_all_file(out_path, &flen);
        assert(raw != NULL);
        uint32_t raw_off = rd32_le(raw + 20u + 20u); /* section 0 PointerToRawData */
        assert(raw_off + 16u <= flen);
        uint32_t adrp = rd32_le(raw + raw_off + 0u);
        uint32_t add  = rd32_le(raw + raw_off + 4u);
        uint32_t ldrw = rd32_le(raw + raw_off + 8u);
        uint32_t ldrx = rd32_le(raw + raw_off + 12u);
        /* Verify encoded immediates */
        uint32_t dec_adrp = (((adrp >> 5u) & 0x7FFFFu) << 2u) | ((adrp >> 29u) & 3u);
        assert(dec_adrp == 0x1008u);
        assert(((add >> 10u) & 0xFFFu) == 0x008u);
        assert(((ldrw >> 10u) & 0xFFFu) == 3u); /* 12 >> 2 */
        assert(((ldrx >> 10u) & 0xFFFu) == 2u); /* 16 >> 3 */
        free(raw);
        pir_obj_destroy(&obj);
    }
    {
        /* Out-of-range ADRP addend (+0x100000, -0x100001) -> fail */
        int64_t bad[2] = { 0x100000, -0x100001 };
        for (size_t i = 0u; i < 2u; ++i) {
            PirObj obj;
            pir_obj_init(&obj, t_a64);
            uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
            uint32_t sym  = pir_obj_define_sym(&obj, "fn", false, text, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_FUNC);
            pir_obj_emit_u32_le(&obj, text, 0x90000000u);
            pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_ADR_PREL_PG21, bad[i]);
            assert(!pir_obj_write_coff(&obj, t_a64, out_path));
            pir_obj_destroy(&obj);
        }
        /* Misaligned LDST32 / LDST64 addends -> fail */
        {
            PirObj obj;
            pir_obj_init(&obj, t_a64);
            uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
            uint32_t sym  = pir_obj_define_sym(&obj, "fn", false, text, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_FUNC);
            pir_obj_emit_u32_le(&obj, text, 0xB9400000u);
            pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_LDST32_LO12, 2);
            assert(!pir_obj_write_coff(&obj, t_a64, out_path));
            pir_obj_destroy(&obj);
        }
        {
            PirObj obj;
            pir_obj_init(&obj, t_a64);
            uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
            uint32_t sym  = pir_obj_define_sym(&obj, "fn", false, text, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_FUNC);
            pir_obj_emit_u32_le(&obj, text, 0xF9400000u);
            pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_LDST64_LO12, 4);
            assert(!pir_obj_write_coff(&obj, t_a64, out_path));
            pir_obj_destroy(&obj);
        }
        /* Unsupported non-zero addend on BRANCH26 -> fail */
        {
            PirObj obj;
            pir_obj_init(&obj, t_a64);
            uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
            uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
            pir_obj_emit_u32_le(&obj, text, 0x94000000u);
            pir_obj_add_reloc(&obj, text, 0u, sym, PIR_REL_A64_CALL26, 4);
            assert(!pir_obj_write_coff(&obj, t_a64, out_path));
            pir_obj_destroy(&obj);
        }
        /* OOB ABS64 in COFF -> fail */
        {
            PirObj obj;
            pir_obj_init(&obj, t_x64);
            uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
            uint32_t sym  = pir_obj_define_sym(&obj, "g", false, data, 0u, 4u, PIR_SYM_GLOBAL, PIR_SYM_OBJECT);
            pir_obj_emit_u32_le(&obj, data, 0u);
            pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS64, 0);
            assert(!pir_obj_write_coff(&obj, t_x64, out_path));
            pir_obj_destroy(&obj);
        }
    }

    remove(out_path);
}

static void test_elf_rel_bounds_and_overflow(void) {
    PirTargetSpec t_i386_s   = must_target("i386-unknown-linux-gnu");
    PirTargetSpec t_mipsbe_s = must_target("mips-unknown-linux-gnu");
    PirTargetSpec t_x64_s    = must_target("x86_64-unknown-linux-gnu");
    const PirTargetSpec *t_i386   = &t_i386_s;
    const PirTargetSpec *t_mipsbe = &t_mipsbe_s;
    const PirTargetSpec *t_x64    = &t_x64_s;
    char out_path[512];
    make_tmp_path(out_path, sizeof(out_path), "audit_a3a_elf.o");

    /* 1. ELF32 SHT_REL OOB offset with non-zero addend MUST fail (previously silently skipped!) */
    {
        PirObj obj;
        pir_obj_init(&obj, t_i386);
        uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u16_le(&obj, data, 0u); /* only 2 bytes */
        pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS32, 16);
        assert(!pir_obj_write_elf(&obj, t_i386, out_path));
        pir_obj_destroy(&obj);
    }

    /* 2. ELF32 SHT_REL addend overflow (> INT32_MAX) MUST fail */
    {
        PirObj obj;
        pir_obj_init(&obj, t_i386);
        uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u32_le(&obj, data, 0u);
        pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS32, (int64_t)INT32_MAX + 1);
        assert(!pir_obj_write_elf(&obj, t_i386, out_path));
        pir_obj_destroy(&obj);
    }

    /* 3. ELF32 SHT_REL in-place cur + addend signed 32-bit overflow MUST fail */
    {
        PirObj obj;
        pir_obj_init(&obj, t_i386);
        uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u32_le(&obj, data, 0x7FFFFFF0u);
        pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS32, 0x20);
        assert(!pir_obj_write_elf(&obj, t_i386, out_path));
        pir_obj_destroy(&obj);
    }

    /* 4. ELF32 SHT_REL valid in-place addend (LE and BE) succeeds */
    {
        PirObj obj;
        pir_obj_init(&obj, t_mipsbe);
        uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u32_be(&obj, data, 0u);
        pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS32, 42);
        assert(pir_obj_write_elf(&obj, t_mipsbe, out_path));
        pir_obj_destroy(&obj);
    }

    /* 5. ELF32 SHT_REL unsupported non-zero addend on PIR_REL_ELF_RAW MUST fail */
    {
        PirObj obj;
        pir_obj_init(&obj, t_i386);
        uint32_t text = pir_obj_get_section(&obj, PIR_SEC_TEXT, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u32_le(&obj, text, 0u);
        pir_obj_add_elf_reloc(&obj, text, 0u, sym, 1u, 12);
        assert(!pir_obj_write_elf(&obj, t_i386, out_path));
        pir_obj_destroy(&obj);
    }

    /* 6. ELF64 OOB ABS64 / REL32 MUST fail */
    {
        PirObj obj;
        pir_obj_init(&obj, t_x64);
        uint32_t data = pir_obj_get_section(&obj, PIR_SEC_DATA, NULL);
        uint32_t sym  = pir_obj_find_or_add_sym(&obj, "ext", false);
        pir_obj_emit_u32_le(&obj, data, 0u);
        pir_obj_add_reloc(&obj, data, 0u, sym, PIR_REL_ABS64, 0);
        assert(!pir_obj_write_elf(&obj, t_x64, out_path));
        pir_obj_destroy(&obj);
    }

    remove(out_path);
}

int main(void) {
    test_sec_patch_bounds();
    test_macho_arm64_addend_and_subtractor();
    test_coff_fixes();
    test_elf_rel_bounds_and_overflow();
    printf("audit_a3a_obj_test: ALL PASSED\n");
    return 0;
}
