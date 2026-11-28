/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal C99 static linker for 32-bit Big-Endian SPARCv8 ELF32 (EM_SPARC = 2).
 *
 * Links LLVM-MC / clang-assembled SPARCv8 ELF32 relocatable object files (.o)
 * into a flat bootable ELF32 executable at 0x40000000 for QEMU leon3_generic.
 *
 * Usage: sparc32_ld -o <out.elf> <obj1.o> [obj2.o ...]
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8u) | p[1]);
}
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u)  | (uint32_t)p[3];
}
static void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8u); p[1] = (uint8_t)(v & 0xFFu);
}
static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24u); p[1] = (uint8_t)(v >> 16u);
    p[2] = (uint8_t)(v >> 8u);  p[3] = (uint8_t)(v & 0xFFu);
}

typedef enum {
    OSEC_TEXT = 0,
    OSEC_RODATA,
    OSEC_DATA,
    OSEC_BSS,
    OSEC_COUNT
} OutSecId;

typedef struct {
    uint8_t *buf;
    uint32_t len;
    uint32_t cap;
    uint32_t vaddr;
} OutSec;

static void osec_append(OutSec *s, const uint8_t *src, uint32_t n, uint32_t align, bool is_bss) {
    if (align < 1u) align = 1u;
    uint32_t rem = s->len % align;
    uint32_t pad = rem ? (align - rem) : 0u;
    uint32_t need = s->len + pad + n;
    if (!is_bss && need > s->cap) {
        uint32_t ncap = s->cap ? s->cap * 2u : 4096u;
        while (ncap < need) ncap *= 2u;
        s->buf = (uint8_t *)realloc(s->buf, ncap);
        if (!s->buf) abort();
        s->cap = ncap;
    }
    if (!is_bss) {
        if (pad > 0u) memset(s->buf + s->len, 0, pad);
        if (n > 0u) {
            if (src) memcpy(s->buf + s->len + pad, src, n);
            else     memset(s->buf + s->len + pad, 0, n);
        }
    }
    s->len = need;
}

typedef struct {
    char    *name;
    uint32_t sh_type;
    uint32_t sh_flags;
    uint32_t sh_offset;
    uint32_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint32_t sh_align;
    uint32_t sh_entsize;
    int      out_sec;   /* OutSecId or -1 if not allocated */
    uint32_t out_off;   /* byte offset within OutSec */
} InSec;

typedef struct {
    const char *path;
    uint8_t    *raw;
    size_t      raw_len;
    InSec      *secs;
    uint32_t    nsec;
    uint32_t    symtab_idx;
    uint32_t    strtab_idx;
    uint32_t    nsyms;
} ObjFile;

typedef struct {
    char    *name;
    int      out_sec;
    uint32_t out_off;
    bool     is_weak;
} GlobSym;

typedef struct {
    GlobSym *items;
    uint32_t len;
    uint32_t cap;
} GlobTab;

static GlobSym *glob_find(GlobTab *gt, const char *name) {
    for (uint32_t i = 0u; i < gt->len; ++i) {
        if (strcmp(gt->items[i].name, name) == 0) return &gt->items[i];
    }
    return NULL;
}

static void glob_define(GlobTab *gt, const char *name, int osec, uint32_t off, bool is_weak) {
    GlobSym *ex = glob_find(gt, name);
    if (ex) {
        if (ex->is_weak && !is_weak) {
            ex->out_sec = osec;
            ex->out_off = off;
            ex->is_weak = false;
        }
        return;
    }
    if (gt->len == gt->cap) {
        uint32_t ncap = gt->cap ? gt->cap * 2u : 256u;
        gt->items = (GlobSym *)realloc(gt->items, (size_t)ncap * sizeof(GlobSym));
        if (!gt->items) abort();
        gt->cap = ncap;
    }
    GlobSym *g = &gt->items[gt->len++];
    g->name    = strdup(name);
    g->out_sec = osec;
    g->out_off = off;
    g->is_weak = is_weak;
}

static bool load_obj(ObjFile *obj, const char *path) {
    memset(obj, 0, sizeof(*obj));
    obj->path = path;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "sparc32_ld: cannot open '%s': %s\n", path, strerror(errno));
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    rewind(fp);
    if (sz < 52) { fclose(fp); fprintf(stderr, "sparc32_ld: '%s' too small\n", path); return false; }
    obj->raw = (uint8_t *)malloc((size_t)sz);
    if (!obj->raw) abort();
    obj->raw_len = fread(obj->raw, 1u, (size_t)sz, fp);
    fclose(fp);

    if (obj->raw[0] != 0x7Fu || obj->raw[1] != 'E' || obj->raw[2] != 'L' || obj->raw[3] != 'F' ||
        obj->raw[4] != 1u || obj->raw[5] != 2u) {
        fprintf(stderr, "sparc32_ld: '%s' is not big-endian ELF32\n", path);
        return false;
    }
    uint32_t shoff     = rd_be32(obj->raw + 32);
    uint16_t shentsize = rd_be16(obj->raw + 46);
    uint16_t shnum     = rd_be16(obj->raw + 48);
    uint16_t shstrndx  = rd_be16(obj->raw + 50);

    obj->nsec = shnum;
    obj->secs = (InSec *)calloc(shnum, sizeof(InSec));
    if (!obj->secs) abort();

    const uint8_t *shstr_hdr = obj->raw + shoff + (size_t)shstrndx * shentsize;
    const char *shstr = (const char *)(obj->raw + rd_be32(shstr_hdr + 16));

    for (uint32_t i = 0u; i < shnum; ++i) {
        const uint8_t *sh = obj->raw + shoff + (size_t)i * shentsize;
        InSec *s = &obj->secs[i];
        uint32_t name_off = rd_be32(sh + 0);
        s->name       = strdup(shstr + name_off);
        s->sh_type    = rd_be32(sh + 4);
        s->sh_flags   = rd_be32(sh + 8);
        s->sh_offset  = rd_be32(sh + 16);
        s->sh_size    = rd_be32(sh + 20);
        s->sh_link    = rd_be32(sh + 24);
        s->sh_info    = rd_be32(sh + 28);
        s->sh_align   = rd_be32(sh + 32);
        s->sh_entsize = rd_be32(sh + 36);
        s->out_sec    = -1;
        if (s->sh_type == 2u) { /* SHT_SYMTAB */
            obj->symtab_idx = i;
            obj->strtab_idx = s->sh_link;
            obj->nsyms      = s->sh_size / (s->sh_entsize ? s->sh_entsize : 16u);
        }
    }
    return true;
}

static uint32_t resolve_sym(const ObjFile *obj, uint32_t sym_idx,
                            const OutSec *osecs, GlobTab *gt, bool *ok) {
    const InSec *sym_s = &obj->secs[obj->symtab_idx];
    const InSec *str_s = &obj->secs[obj->strtab_idx];
    const uint8_t *se  = obj->raw + sym_s->sh_offset + (size_t)sym_idx * 16u;
    uint32_t st_name   = rd_be32(se + 0);
    uint32_t st_value  = rd_be32(se + 4);
    uint8_t  st_info   = se[12];
    uint16_t st_shndx  = rd_be16(se + 14);
    uint8_t  bind      = st_info >> 4u;
    const char *name   = (const char *)(obj->raw + str_s->sh_offset + st_name);

    if (st_shndx == 0xFFF1u) return st_value; /* SHN_ABS */
    if (bind == 0u && st_shndx != 0u && st_shndx < obj->nsec) {
        const InSec *sec = &obj->secs[st_shndx];
        if (sec->out_sec >= 0) return osecs[sec->out_sec].vaddr + sec->out_off + st_value;
    }
    GlobSym *g = glob_find(gt, name);
    if (g) return osecs[g->out_sec].vaddr + g->out_off;
    /* Linker-provided symbols */
    uint32_t bss_start = osecs[OSEC_BSS].vaddr;
    uint32_t bss_end   = (bss_start + osecs[OSEC_BSS].len + 15u) & ~15u;
    if (strcmp(name, "__bss_start") == 0)  return bss_start;
    if (strcmp(name, "__bss_end") == 0)    return bss_end;
    if (strcmp(name, "__heap_start") == 0) return (bss_end + 4095u) & ~4095u;
    if (strcmp(name, "__heap_end") == 0)   return 0x43000000u;
    if (strcmp(name, "_stack_top") == 0)   return 0x43FF0000u;

    fprintf(stderr, "sparc32_ld: undefined symbol '%s' (referenced by %s)\n", name, obj->path);
    *ok = false;
    return 0u;
}

int main(int argc, char **argv) {
    const char *out_path = NULL;
    const char *in_paths[64];
    int nin = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (nin < 64) in_paths[nin++] = argv[i];
    }
    if (!out_path || nin == 0) {
        fprintf(stderr, "Usage: sparc32_ld -o <out.elf> <obj1.o> [obj2.o ...]\n");
        return 1;
    }

    ObjFile *objs = (ObjFile *)calloc((size_t)nin, sizeof(ObjFile));
    if (!objs) abort();
    for (int i = 0; i < nin; ++i) {
        if (!load_obj(&objs[i], in_paths[i])) return 1;
    }

    OutSec osecs[OSEC_COUNT];
    memset(osecs, 0, sizeof(osecs));

    /* 1. Merge allocated sections (.text.boot first, then .text, .rodata, .data/.tdata, .bss/.tbss). */
    for (int pass = 0; pass < 2; ++pass) {
        for (int oi = 0; oi < nin; ++oi) {
            ObjFile *o = &objs[oi];
            for (uint32_t si = 0u; si < o->nsec; ++si) {
                InSec *s = &o->secs[si];
                if ((s->sh_flags & 2u) == 0u) continue; /* !SHF_ALLOC */
                bool is_boot = (strcmp(s->name, ".text.boot") == 0);
                if ((pass == 0) != is_boot) continue;

                OutSecId oid;
                if (s->sh_type == 8u)       oid = OSEC_BSS;    /* SHT_NOBITS */
                else if (s->sh_flags & 4u)  oid = OSEC_TEXT;   /* SHF_EXECINSTR */
                else if (s->sh_flags & 1u)  oid = OSEC_DATA;   /* SHF_WRITE */
                else                        oid = OSEC_RODATA;

                uint32_t al = s->sh_align > 0u ? s->sh_align : 4u;
                if (oid == OSEC_TEXT && al < 4u) al = 4u;
                uint32_t rem = osecs[oid].len % al;
                uint32_t pad = rem ? (al - rem) : 0u;
                s->out_sec = (int)oid;
                s->out_off = osecs[oid].len + pad;
                osec_append(&osecs[oid], (oid == OSEC_BSS) ? NULL : (o->raw + s->sh_offset),
                            s->sh_size, al, oid == OSEC_BSS);
            }
        }
    }

    /* 2. Collect global & weak symbol definitions (and SHN_COMMON -> BSS). */
    GlobTab gt;
    memset(&gt, 0, sizeof(gt));
    for (int oi = 0; oi < nin; ++oi) {
        ObjFile *o = &objs[oi];
        if (o->symtab_idx == 0u) continue;
        const InSec *sym_s = &o->secs[o->symtab_idx];
        const InSec *str_s = &o->secs[o->strtab_idx];
        for (uint32_t k = 1u; k < o->nsyms; ++k) {
            const uint8_t *se = o->raw + sym_s->sh_offset + (size_t)k * 16u;
            uint32_t st_name  = rd_be32(se + 0);
            uint32_t st_value = rd_be32(se + 4);
            uint32_t st_size  = rd_be32(se + 8);
            uint8_t  bind     = se[12] >> 4u;
            uint16_t shndx    = rd_be16(se + 14);
            if (bind != 1u && bind != 2u) continue; /* STB_GLOBAL or STB_WEAK */
            const char *name = (const char *)(o->raw + str_s->sh_offset + st_name);
            if (shndx == 0xFFF2u) { /* SHN_COMMON */
                if (!glob_find(&gt, name)) {
                    uint32_t al = st_value ? st_value : 4u;
                    uint32_t rem = osecs[OSEC_BSS].len % al;
                    uint32_t off = osecs[OSEC_BSS].len + (rem ? al - rem : 0u);
                    osec_append(&osecs[OSEC_BSS], NULL, st_size, al, true);
                    glob_define(&gt, name, OSEC_BSS, off, bind == 2u);
                }
            } else if (shndx != 0u && shndx < o->nsec && o->secs[shndx].out_sec >= 0) {
                glob_define(&gt, name, o->secs[shndx].out_sec,
                            o->secs[shndx].out_off + st_value, bind == 2u);
            }
        }
    }

    /* 3. Assign virtual addresses starting at 0x40000000 (LEON3 RAM base). */
    uint32_t base_va = 0x40000000u;
    uint32_t va = base_va;
    for (int i = 0; i < OSEC_COUNT; ++i) {
        va = (va + 15u) & ~15u;
        osecs[i].vaddr = va;
        va += osecs[i].len;
    }

    /* 4. Apply SPARC32 RELA relocations (SHT_RELA = 4). */
    bool ok = true;
    for (int oi = 0; oi < nin; ++oi) {
        ObjFile *o = &objs[oi];
        for (uint32_t si = 0u; si < o->nsec; ++si) {
            InSec *rs = &o->secs[si];
            if (rs->sh_type != 4u) continue; /* SHT_RELA */
            if (rs->sh_info >= o->nsec) continue;
            InSec *ts = &o->secs[rs->sh_info];
            if (ts->out_sec < 0 || ts->out_sec == OSEC_BSS) continue;
            uint32_t nrel = rs->sh_size / 12u;
            for (uint32_t r = 0u; r < nrel; ++r) {
                const uint8_t *re = o->raw + rs->sh_offset + (size_t)r * 12u;
                uint32_t r_off  = rd_be32(re + 0);
                uint32_t r_info = rd_be32(re + 4);
                int32_t  r_add  = (int32_t)rd_be32(re + 8);
                uint32_t sym_i  = r_info >> 8u;
                uint8_t  rtype  = (uint8_t)(r_info & 0xFFu);

                uint32_t S = resolve_sym(o, sym_i, osecs, &gt, &ok);
                uint32_t P = osecs[ts->out_sec].vaddr + ts->out_off + r_off;
                uint32_t val = (uint32_t)((int64_t)S + (int64_t)r_add);
                uint8_t *loc = osecs[ts->out_sec].buf + ts->out_off + r_off;

                switch (rtype) {
                    case 0u: /* R_SPARC_NONE */
                        break;
                    case 3u: /* R_SPARC_32 */
                    case 23u: /* R_SPARC_UA32 */
                        wr_be32(loc, val);
                        break;
                    case 2u: /* R_SPARC_16 */
                        wr_be16(loc, (uint16_t)(val & 0xFFFFu));
                        break;
                    case 1u: /* R_SPARC_8 */
                        loc[0] = (uint8_t)(val & 0xFFu);
                        break;
                    case 6u: /* R_SPARC_DISP32 */
                        wr_be32(loc, val - P);
                        break;
                    case 7u: /* R_SPARC_WDISP30 (call) */ {
                        uint32_t ins = rd_be32(loc);
                        uint32_t disp = (uint32_t)((int32_t)(val - P) >> 2);
                        wr_be32(loc, (ins & 0xC0000000u) | (disp & 0x3FFFFFFFu));
                        break;
                    }
                    case 8u: /* R_SPARC_WDISP22 (branch) */ {
                        uint32_t ins = rd_be32(loc);
                        uint32_t disp = (uint32_t)((int32_t)(val - P) >> 2);
                        wr_be32(loc, (ins & 0xFFC00000u) | (disp & 0x003FFFFFu));
                        break;
                    }
                    case 9u: /* R_SPARC_HI22 */ {
                        uint32_t ins = rd_be32(loc);
                        wr_be32(loc, (ins & 0xFFC00000u) | ((val >> 10u) & 0x003FFFFFu));
                        break;
                    }
                    case 12u: /* R_SPARC_LO10 */ {
                        uint32_t ins = rd_be32(loc);
                        wr_be32(loc, (ins & 0xFFFFFC00u) | (val & 0x000003FFu));
                        break;
                    }
                    case 10u: /* R_SPARC_22 */ {
                        uint32_t ins = rd_be32(loc);
                        wr_be32(loc, (ins & 0xFFC00000u) | (val & 0x003FFFFFu));
                        break;
                    }
                    case 11u: /* R_SPARC_13 */ {
                        uint32_t ins = rd_be32(loc);
                        wr_be32(loc, (ins & 0xFFFFE000u) | (val & 0x00001FFFu));
                        break;
                    }
                    case 56u: /* R_SPARC_TLS_LE_HIX22 */ {
                        uint32_t ins = rd_be32(loc);
                        wr_be32(loc, (ins & 0xFFC00000u) | (((~val) >> 10u) & 0x003FFFFFu));
                        break;
                    }
                    case 57u: /* R_SPARC_TLS_LE_LOX10 */ {
                        uint32_t ins = rd_be32(loc);
                        wr_be32(loc, (ins & 0xFFFFE000u) | 0x1C00u | (val & 0x000003FFu));
                        break;
                    }
                    default:
                        fprintf(stderr, "sparc32_ld: unsupported reloc type %u in %s\n", rtype, o->path);
                        ok = false;
                        break;
                }
            }
        }
    }
    if (!ok) return 1;

    GlobSym *ent = glob_find(&gt, "_start");
    if (!ent) { fprintf(stderr, "sparc32_ld: undefined entry symbol '_start'\n"); return 1; }
    uint32_t entry_va = osecs[ent->out_sec].vaddr + ent->out_off;

    /* 5. Write single-PT_LOAD big-endian ELF32 executable (EM_SPARC = 2). */
    uint32_t file_off = 0x1000u;
    uint32_t filesz   = (osecs[OSEC_DATA].vaddr - base_va) + osecs[OSEC_DATA].len;
    uint32_t memsz    = (osecs[OSEC_BSS].vaddr  - base_va) + osecs[OSEC_BSS].len;

    uint8_t *img = (uint8_t *)calloc((size_t)(file_off + filesz), 1u);
    if (!img) abort();
    img[0] = 0x7Fu; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 1u; img[5] = 2u; img[6] = 1u;
    wr_be16(img + 16, 2u);       /* ET_EXEC */
    wr_be16(img + 18, 2u);       /* EM_SPARC */
    wr_be32(img + 20, 1u);
    wr_be32(img + 24, entry_va);
    wr_be32(img + 28, 52u);
    wr_be16(img + 40, 52u);
    wr_be16(img + 42, 32u);
    wr_be16(img + 44, 1u);

    uint8_t *ph = img + 52;
    wr_be32(ph + 0,  1u);        /* PT_LOAD */
    wr_be32(ph + 4,  file_off);
    wr_be32(ph + 8,  base_va);
    wr_be32(ph + 12, base_va);
    wr_be32(ph + 16, filesz);
    wr_be32(ph + 20, memsz);
    wr_be32(ph + 24, 7u);
    wr_be32(ph + 28, 0x1000u);

    for (int i = 0; i < OSEC_BSS; ++i) {
        if (osecs[i].len > 0u) {
            memcpy(img + file_off + (osecs[i].vaddr - base_va), osecs[i].buf, osecs[i].len);
        }
    }

    FILE *out = fopen(out_path, "wb");
    if (!out) { fprintf(stderr, "sparc32_ld: cannot write '%s'\n", out_path); return 1; }
    bool wok = (fwrite(img, 1u, (size_t)(file_off + filesz), out) == (size_t)(file_off + filesz));
    fclose(out);
    free(img);
    return wok ? 0 : 1;
}
