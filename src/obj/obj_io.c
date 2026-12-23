/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared Binary Serialization, Endian Helpers, File I/O, and ELF Header Emitters.
 * Zero dependency on IR or compiler backends so both pirc and standalone pirld link cleanly.
 */

#include "obj/obj_fmt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void pir_bb_reserve(PirByteBuf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len) abort();
    size_t need = b->len + extra;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap : 512u;
    while (nc < need) {
        nc = (nc > SIZE_MAX / 2u) ? need : (nc * 2u);
    }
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
void pir_bb_u32_be(PirByteBuf *b, uint32_t v) { pir_bb_u32(b, v, true); }
void pir_bb_u64_be(PirByteBuf *b, uint64_t v) { pir_bb_u64(b, v, true); }

void pir_bb_align(PirByteBuf *b, size_t al) {
    if (al <= 1u) return;
    size_t rem = b->len % al;
    if (rem != 0u) pir_bb_zeros(b, al - rem);
}

void pir_bb_fixed8(PirByteBuf *b, const char *s) {
    char tmp[8];
    memset(tmp, 0, sizeof(tmp));
    size_t n = strlen(s);
    if (n > 8u) n = 8u;
    memcpy(tmp, s, n);
    pir_bb_append(b, tmp, 8u);
}

void pir_bb_fixed16(PirByteBuf *b, const char *s) {
    char tmp[16];
    memset(tmp, 0, sizeof(tmp));
    size_t n = strlen(s);
    if (n > 16u) n = 16u;
    memcpy(tmp, s, n);
    pir_bb_append(b, tmp, 16u);
}

void pir_bb_uleb128(PirByteBuf *b, uint64_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7u;
        if (v != 0u) byte |= 0x80u;
        pir_bb_u8(b, byte);
    } while (v != 0u);
}

uint32_t pir_bb_strtab_add(PirByteBuf *st, const char *s) {
    if (st->len == 0u) pir_bb_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    pir_bb_append(st, s, strlen(s) + 1u);
    return off;
}

uint16_t pir_buf_read_u16(const uint8_t *src, bool be) {
    if (be) {
        return (uint16_t)(((uint16_t)src[0] << 8u) | (uint16_t)src[1]);
    }
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8u));
}

uint32_t pir_buf_read_u32(const uint8_t *src, bool be) {
    if (be) {
        return ((uint32_t)src[0] << 24u) | ((uint32_t)src[1] << 16u)
             | ((uint32_t)src[2] << 8u)  | (uint32_t)src[3];
    }
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8u)
         | ((uint32_t)src[2] << 16u) | ((uint32_t)src[3] << 24u);
}

uint64_t pir_buf_read_u64(const uint8_t *src, bool be) {
    if (be) {
        return ((uint64_t)pir_buf_read_u32(src, true) << 32u)
             | (uint64_t)pir_buf_read_u32(src + 4u, true);
    }
    return (uint64_t)pir_buf_read_u32(src, false)
         | ((uint64_t)pir_buf_read_u32(src + 4u, false) << 32u);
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

uint64_t pir_align_up_u64(uint64_t v, uint64_t align) {
    if (align <= 1u) return v;
    uint64_t rem = v % align;
    return rem ? (v + (align - rem)) : v;
}

uint32_t pir_log2_align_u32(uint32_t align) {
    uint32_t p = 0u;
    while (align > 1u && p < 31u) {
        align >>= 1u;
        p++;
    }
    return p;
}

bool pir_range_ok(size_t total, uint64_t off, uint64_t sz) {
    return off <= (uint64_t)total && sz <= (uint64_t)total - off;
}

bool pir_mul_u64_ok(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) return false;
    if (out) *out = a * b;
    return true;
}

char *pir_strtab_dup(const uint8_t *tab, size_t tab_len, size_t off) {
    if (!tab || off >= tab_len) {
        char *empty = (char *)malloc(1u);
        if (!empty) abort();
        empty[0] = '\0';
        return empty;
    }
    const uint8_t *start = tab + off;
    size_t rem = tab_len - off;
    const void *nul = memchr(start, '\0', rem);
    size_t n = nul ? (size_t)((const uint8_t *)nul - start) : rem;
    char *p = (char *)malloc(n + 1u);
    if (!p) abort();
    if (n > 0u) memcpy(p, start, n);
    p[n] = '\0';
    return p;
}

uint32_t pir_fnv1a32_str(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

uint64_t pir_fnv1a64_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0u; i < n; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

uint8_t *pir_obj_read_file(const char *path, size_t *out_len) {
    if (out_len) *out_len = 0u;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    struct stat st;
    if (fstat(fileno(fp), &st) == 0 && S_ISDIR(st.st_mode)) {
        fclose(fp);
        return NULL;
    }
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
    if (!buf) {
        fclose(fp);
        abort();
    }
    size_t got = (sz > 0) ? fread(buf, 1u, (size_t)sz, fp) : 0u;
    bool err = (ferror(fp) != 0) || (got != (size_t)sz);
    fclose(fp);
    if (err) {
        free(buf);
        return NULL;
    }
    buf[got] = 0u;
    if (out_len) *out_len = got;
    return buf;
}

bool pir_obj_write_file(const char *path, const uint8_t *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    bool ok = (len == 0u || fwrite(data, 1u, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    return ok;
}

bool pir_obj_write_exec_file(const char *path, const uint8_t *data, size_t len) {
    /* Unlink first so macOS XNU never reuses a cached code-signature vnode on overwrite. */
    (void)unlink(path);
    if (!pir_obj_write_file(path, data, len)) return false;
    (void)chmod(path, 0755);
    return true;
}

/* =========================================================================
 * Shared ARM64 / x86-64 Instruction Patching & Indirect Stub Emitters
 * ========================================================================= */

uint32_t pir_a64_encode_adrp(uint32_t base_insn, int64_t page_delta) {
    uint32_t imm21 = (uint32_t)((uint64_t)page_delta >> 12u) & 0x1FFFFFu;
    return (base_insn & 0x9F00001Fu)
         | ((imm21 & 3u) << 29u)
         | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
}

void pir_a64_patch_lo12(uint8_t *loc, uint64_t val, unsigned shift) {
    uint32_t insn  = pir_buf_read_u32(loc, false);
    uint32_t imm12 = (uint32_t)((val & 0xFFFu) >> shift);
    pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
}

void pir_a64_patch_branch26(uint8_t *loc, int64_t byte_delta) {
    uint32_t insn  = pir_buf_read_u32(loc, false);
    uint32_t imm26 = (uint32_t)((uint64_t)byte_delta >> 2u) & 0x03FFFFFFu;
    pir_buf_patch_u32(loc, (insn & 0xFC000000u) | imm26, false);
}

void pir_emit_ind_stub_a64(uint8_t out[12], uint64_t stub_va, uint64_t slot_va) {
    int64_t pdelta = (int64_t)(slot_va & ~UINT64_C(0xFFF)) - (int64_t)(stub_va & ~UINT64_C(0xFFF));
    uint32_t adrp  = pir_a64_encode_adrp(0x90000010u, pdelta);
    uint32_t ldr   = 0xF9400210u | ((uint32_t)((slot_va & 0xFFFu) >> 3u) << 10u);
    uint32_t br    = 0xD61F0200u;
    pir_buf_patch_u32(out + 0u, adrp, false);
    pir_buf_patch_u32(out + 4u, ldr,  false);
    pir_buf_patch_u32(out + 8u, br,   false);
}

void pir_emit_ind_stub_x64(uint8_t out[6], uint64_t stub_va, uint64_t slot_va) {
    out[0] = 0xFFu;
    out[1] = 0x25u;
    pir_buf_patch_u32(out + 2u, (uint32_t)((int64_t)slot_va - (int64_t)(stub_va + 6u)), false);
}

/* =========================================================================
 * Shared ELF Header Emitters
 * ========================================================================= */

void pir_elf_emit_ehdr(PirByteBuf *out, bool is_64, bool be, uint8_t osabi,
                       uint16_t e_type, uint16_t e_machine, uint64_t e_entry,
                       uint64_t e_phoff, uint64_t e_shoff, uint32_t e_flags,
                       uint16_t e_phnum, uint16_t e_shnum, uint16_t e_shstrndx) {
    uint16_t ehdr_sz = is_64 ? 64u : 52u;
    uint16_t phdr_sz = e_phnum ? (is_64 ? 56u : 32u) : 0u;
    uint16_t shdr_sz = (e_shoff != 0u || e_shnum != 0u) ? (is_64 ? 64u : 40u) : 0u;
    uint8_t ident[16] = {
        0x7Fu, 'E', 'L', 'F',
        (uint8_t)(is_64 ? ELF_CLASS_64 : ELF_CLASS_32),
        (uint8_t)(be ? ELF_DATA_MSB : ELF_DATA_LSB),
        1u,    /* EV_CURRENT */
        osabi,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    pir_bb_append(out, ident, 16u);
    pir_bb_u16(out, e_type, be);
    pir_bb_u16(out, e_machine, be);
    pir_bb_u32(out, 1u, be); /* EV_CURRENT */
    if (is_64) {
        pir_bb_u64(out, e_entry, be);
        pir_bb_u64(out, e_phoff, be);
        pir_bb_u64(out, e_shoff, be);
    } else {
        pir_bb_u32(out, (uint32_t)e_entry, be);
        pir_bb_u32(out, (uint32_t)e_phoff, be);
        pir_bb_u32(out, (uint32_t)e_shoff, be);
    }
    pir_bb_u32(out, e_flags, be);
    pir_bb_u16(out, ehdr_sz, be);
    pir_bb_u16(out, phdr_sz, be);
    pir_bb_u16(out, e_phnum, be);
    pir_bb_u16(out, shdr_sz, be);
    pir_bb_u16(out, e_shnum, be);
    pir_bb_u16(out, e_shstrndx, be);
}

void pir_elf_emit_phdr(PirByteBuf *out, bool is_64, bool be,
                       uint32_t p_type, uint32_t p_flags, uint64_t p_offset,
                       uint64_t p_vaddr, uint64_t p_paddr,
                       uint64_t p_filesz, uint64_t p_memsz, uint64_t p_align) {
    if (is_64) {
        pir_bb_u32(out, p_type, be);
        pir_bb_u32(out, p_flags, be);
        pir_bb_u64(out, p_offset, be);
        pir_bb_u64(out, p_vaddr, be);
        pir_bb_u64(out, p_paddr, be);
        pir_bb_u64(out, p_filesz, be);
        pir_bb_u64(out, p_memsz, be);
        pir_bb_u64(out, p_align, be);
    } else {
        pir_bb_u32(out, p_type, be);
        pir_bb_u32(out, (uint32_t)p_offset, be);
        pir_bb_u32(out, (uint32_t)p_vaddr, be);
        pir_bb_u32(out, (uint32_t)p_paddr, be);
        pir_bb_u32(out, (uint32_t)p_filesz, be);
        pir_bb_u32(out, (uint32_t)p_memsz, be);
        pir_bb_u32(out, p_flags, be);
        pir_bb_u32(out, (uint32_t)p_align, be);
    }
}

void pir_elf_emit_shdr(PirByteBuf *out, bool is_64, bool be,
                       uint32_t sh_name, uint32_t sh_type,
                       uint64_t sh_flags, uint64_t sh_addr, uint64_t sh_offset,
                       uint64_t sh_size, uint32_t sh_link, uint32_t sh_info,
                       uint64_t sh_addralign, uint64_t sh_entsize) {
    if (is_64) {
        pir_bb_u32(out, sh_name, be);
        pir_bb_u32(out, sh_type, be);
        pir_bb_u64(out, sh_flags, be);
        pir_bb_u64(out, sh_addr, be);
        pir_bb_u64(out, sh_offset, be);
        pir_bb_u64(out, sh_size, be);
        pir_bb_u32(out, sh_link, be);
        pir_bb_u32(out, sh_info, be);
        pir_bb_u64(out, sh_addralign, be);
        pir_bb_u64(out, sh_entsize, be);
    } else {
        pir_bb_u32(out, sh_name, be);
        pir_bb_u32(out, sh_type, be);
        pir_bb_u32(out, (uint32_t)sh_flags, be);
        pir_bb_u32(out, (uint32_t)sh_addr, be);
        pir_bb_u32(out, (uint32_t)sh_offset, be);
        pir_bb_u32(out, (uint32_t)sh_size, be);
        pir_bb_u32(out, sh_link, be);
        pir_bb_u32(out, sh_info, be);
        pir_bb_u32(out, (uint32_t)sh_addralign, be);
        pir_bb_u32(out, (uint32_t)sh_entsize, be);
    }
}
