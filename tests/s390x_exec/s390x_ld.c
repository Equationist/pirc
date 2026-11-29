/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal C99 static linker for 64-bit Big-Endian IBM s390x ELF64 (EM_S390 = 22).
 *
 * Links LLVM-MC / clang-assembled s390x ELF64 relocatable object files (.o)
 * into a flat bootable ELF64 executable at 0x00010000 for QEMU s390-ccw-virtio.
 *
 * Usage: s390x_ld -o <out.elf> <obj1.o> [obj2.o ...]
 */

#include <errno.h>
#include <inttypes.h>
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
static uint64_t rd_be64(const uint8_t *p) {
    return ((uint64_t)rd_be32(p) << 32u) | (uint64_t)rd_be32(p + 4);
}
static void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8u); p[1] = (uint8_t)(v & 0xFFu);
}
static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24u); p[1] = (uint8_t)(v >> 16u);
    p[2] = (uint8_t)(v >> 8u);  p[3] = (uint8_t)(v & 0xFFu);
}
static void wr_be64(uint8_t *p, uint64_t v) {
    wr_be32(p, (uint32_t)(v >> 32u));
    wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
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
    uint64_t len;
    uint64_t cap;
    uint64_t vaddr;
} OutSec;

static uint64_t osec_append(OutSec *s, const uint8_t *src, uint64_t n, uint64_t align, bool is_bss) {
    if (align < 1u) align = 1u;
    uint64_t rem = s->len % align;
    uint64_t pad = rem ? (align - rem) : 0u;
    uint64_t off = s->len + pad;
    uint64_t need = off + n;
    if (!is_bss && need > s->cap) {
        uint64_t ncap = s->cap ? s->cap * 2u : 4096u;
        while (ncap < need) ncap *= 2u;
        s->buf = (uint8_t *)realloc(s->buf, (size_t)ncap);
        if (!s->buf) abort();
        s->cap = ncap;
    }
    if (!is_bss) {
        if (pad > 0u) memset(s->buf + s->len, 0, (size_t)pad);
        if (n > 0u) {
            if (src) memcpy(s->buf + off, src, (size_t)n);
            else     memset(s->buf + off, 0, (size_t)n);
        }
    }
    s->len = need;
    return off;
}

typedef struct {
    char    *name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_align;
    uint64_t sh_entsize;
    int      out_sec;
    uint64_t out_off;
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
    uint64_t out_off;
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

static void glob_define(GlobTab *gt, const char *name, int osec, uint64_t off, bool is_weak) {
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
        fprintf(stderr, "s390x_ld: cannot open '%s': %s\n", path, strerror(errno));
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    rewind(fp);
    if (sz < 64) { fclose(fp); fprintf(stderr, "s390x_ld: '%s' too small\n", path); return false; }
    obj->raw = (uint8_t *)malloc((size_t)sz);
    if (!obj->raw) abort();
    obj->raw_len = fread(obj->raw, 1u, (size_t)sz, fp);
    fclose(fp);

    if (obj->raw[0] != 0x7Fu || obj->raw[1] != 'E' || obj->raw[2] != 'L' || obj->raw[3] != 'F' ||
        obj->raw[4] != 2u || obj->raw[5] != 2u) {
        fprintf(stderr, "s390x_ld: '%s' is not big-endian ELF64\n", path);
        return false;
    }
    uint64_t shoff     = rd_be64(obj->raw + 40);
    uint16_t shentsize = rd_be16(obj->raw + 58);
    uint16_t shnum     = rd_be16(obj->raw + 60);
    uint16_t shstrndx  = rd_be16(obj->raw + 62);

    obj->nsec = shnum;
    obj->secs = (InSec *)calloc(shnum, sizeof(InSec));
    if (!obj->secs) abort();

    const uint8_t *shstr_hdr = obj->raw + shoff + (size_t)shstrndx * shentsize;
    const char *shstr = (const char *)(obj->raw + rd_be64(shstr_hdr + 24));

    for (uint32_t i = 0u; i < shnum; ++i) {
        const uint8_t *sh = obj->raw + shoff + (size_t)i * shentsize;
        InSec *s = &obj->secs[i];
        uint32_t name_off = rd_be32(sh + 0);
        s->name       = strdup(shstr + name_off);
        s->sh_type    = rd_be32(sh + 4);
        s->sh_flags   = rd_be64(sh + 8);
        s->sh_offset  = rd_be64(sh + 24);
        s->sh_size    = rd_be64(sh + 32);
        s->sh_link    = rd_be32(sh + 40);
        s->sh_info    = rd_be32(sh + 44);
        s->sh_align   = rd_be64(sh + 48);
        s->sh_entsize = rd_be64(sh + 56);
        s->out_sec    = -1;
        if (s->sh_type == 2u) { /* SHT_SYMTAB */
            obj->symtab_idx = i;
            obj->strtab_idx = s->sh_link;
            obj->nsyms      = (uint32_t)(s->sh_size / (s->sh_entsize ? s->sh_entsize : 24u));
        }
    }
    return true;
}

static uint64_t resolve_sym(const ObjFile *obj, uint32_t sym_idx,
                            const OutSec *osecs, GlobTab *gt, bool *ok) {
    const InSec *sym_s = &obj->secs[obj->symtab_idx];
    const InSec *str_s = &obj->secs[obj->strtab_idx];
    const uint8_t *se  = obj->raw + sym_s->sh_offset + (size_t)sym_idx * 24u;
    uint32_t st_name   = rd_be32(se + 0);
    uint8_t  st_info   = se[4];
    uint16_t st_shndx  = rd_be16(se + 6);
    uint64_t st_value  = rd_be64(se + 8);
    uint8_t  bind      = st_info >> 4u;
    const char *name   = (const char *)(obj->raw + str_s->sh_offset + st_name);

    if (st_shndx == 0xFFF1u) return st_value; /* SHN_ABS */
    if (bind == 0u && st_shndx != 0u && st_shndx < obj->nsec) {
        const InSec *sec = &obj->secs[st_shndx];
        if (sec->out_sec >= 0) return osecs[sec->out_sec].vaddr + sec->out_off + st_value;
    }
    GlobSym *g = glob_find(gt, name);
    if (g) return osecs[g->out_sec].vaddr + g->out_off;

    /* Linker-provided symbols (flat RAM starting at 0x10000, 64 MiB total) */
    uint64_t bss_start = osecs[OSEC_BSS].vaddr;
    uint64_t bss_end   = (bss_start + osecs[OSEC_BSS].len + 15u) & ~UINT64_C(15);
    if (strcmp(name, "__bss_start") == 0)  return bss_start;
    if (strcmp(name, "__bss_end") == 0)    return bss_end;
    if (strcmp(name, "__heap_start") == 0) return (bss_end + 4095u) & ~UINT64_C(4095);
    if (strcmp(name, "__heap_end") == 0)   return UINT64_C(0x03800000);
    if (strcmp(name, "__stack_top") == 0)  return UINT64_C(0x03FF0000);

    if (bind == 2u) return 0u; /* Unresolved weak symbol -> 0 */

    fprintf(stderr, "s390x_ld: undefined symbol '%s' (referenced by %s)\n", name, obj->path);
    *ok = false;
    return 0u;
}

static int classify_in_sec(const InSec *s) {
    if ((s->sh_flags & 2u) == 0u) return -1; /* !SHF_ALLOC */
    if (s->sh_type == 8u) return OSEC_BSS;   /* SHT_NOBITS */
    if ((s->sh_flags & 4u) != 0u) return OSEC_TEXT;   /* SHF_EXECINSTR */
    if ((s->sh_flags & 1u) != 0u) return OSEC_DATA;   /* SHF_WRITE */
    return OSEC_RODATA;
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
        fprintf(stderr, "Usage: s390x_ld -o <out.elf> <obj1.o> [obj2.o ...]\n");
        return 1;
    }

    ObjFile *objs = (ObjFile *)calloc((size_t)nin, sizeof(ObjFile));
    if (!objs) abort();
    for (int i = 0; i < nin; ++i) {
        if (!load_obj(&objs[i], in_paths[i])) return 1;
    }

    OutSec osecs[OSEC_COUNT];
    memset(osecs, 0, sizeof(osecs));

    /* 1. Place .text.startup first so _start lands at exact base 0x10000, then all other sections. */
    for (int pass = 0; pass < 2; ++pass) {
        for (int oi = 0; oi < nin; ++oi) {
            ObjFile *o = &objs[oi];
            for (uint32_t si = 0u; si < o->nsec; ++si) {
                InSec *s = &o->secs[si];
                bool is_startup = (strncmp(s->name, ".text.startup", 13) == 0);
                if ((pass == 0 && !is_startup) || (pass == 1 && is_startup)) continue;
                int os = classify_in_sec(s);
                if (os < 0) continue;
                /* Ensure >= 2B alignment so s390x larl / PC32DBL targets are always even! */
                uint64_t al = s->sh_align < 2u ? 2u : s->sh_align;
                s->out_sec = os;
                s->out_off = osec_append(&osecs[os],
                                         (os == OSEC_BSS) ? NULL : (o->raw + s->sh_offset),
                                         s->sh_size, al, os == OSEC_BSS);
            }
        }
    }

    /* 2. Collect global & COMMON symbols */
    GlobTab gt;
    memset(&gt, 0, sizeof(gt));
    for (int oi = 0; oi < nin; ++oi) {
        ObjFile *o = &objs[oi];
        if (o->symtab_idx == 0u) continue;
        const InSec *sym_s = &o->secs[o->symtab_idx];
        const InSec *str_s = &o->secs[o->strtab_idx];
        for (uint32_t k = 1u; k < o->nsyms; ++k) {
            const uint8_t *se = o->raw + sym_s->sh_offset + (size_t)k * 24u;
            uint32_t st_name  = rd_be32(se + 0);
            uint8_t  st_info  = se[4];
            uint16_t st_shndx = rd_be16(se + 6);
            uint64_t st_value = rd_be64(se + 8);
            uint64_t st_size  = rd_be64(se + 16);
            uint8_t  bind     = st_info >> 4u;
            if (bind == 0u) continue; /* STB_LOCAL */
            const char *name = (const char *)(o->raw + str_s->sh_offset + st_name);
            if (!name[0]) continue;
            if (st_shndx == 0xFFF2u) { /* SHN_COMMON */
                uint64_t al = st_value < 2u ? 2u : st_value;
                uint64_t off = osec_append(&osecs[OSEC_BSS], NULL, st_size, al, true);
                glob_define(&gt, name, OSEC_BSS, off, true);
            } else if (st_shndx != 0u && st_shndx < o->nsec) {
                const InSec *sec = &o->secs[st_shndx];
                if (sec->out_sec >= 0) {
                    glob_define(&gt, name, sec->out_sec, sec->out_off + st_value, bind == 2u);
                }
            }
        }
    }

    /* 3. Assign virtual addresses starting at 0x00020000 (above QEMU s390x -kernel PARMAREA 0x10400..0x10FFF) */
    uint64_t base_va = UINT64_C(0x00020000);
    uint64_t cur_va  = base_va;
    for (int i = 0; i < OSEC_COUNT; ++i) {
        cur_va = (cur_va + 4095u) & ~UINT64_C(4095);
        osecs[i].vaddr = cur_va;
        cur_va += osecs[i].len;
    }

    /* 4. Apply RELA relocations */
    bool ok = true;
    for (int oi = 0; oi < nin; ++oi) {
        ObjFile *o = &objs[oi];
        for (uint32_t si = 0u; si < o->nsec; ++si) {
            const InSec *rs = &o->secs[si];
            if (rs->sh_type != 4u) continue; /* SHT_RELA */
            if (rs->sh_info >= o->nsec) continue;
            const InSec *ts = &o->secs[rs->sh_info];
            if (ts->out_sec < 0 || ts->out_sec == OSEC_BSS) continue;

            uint64_t entsz = rs->sh_entsize ? rs->sh_entsize : 24u;
            uint64_t nrel  = rs->sh_size / entsz;
            for (uint64_t ri = 0u; ri < nrel; ++ri) {
                const uint8_t *re = o->raw + rs->sh_offset + ri * entsz;
                uint64_t r_offset = rd_be64(re + 0);
                uint64_t r_info   = rd_be64(re + 8);
                int64_t  r_addend = (int64_t)rd_be64(re + 16);
                uint32_t r_sym    = (uint32_t)(r_info >> 32u);
                uint32_t r_type   = (uint32_t)(r_info & 0xFFFFFFFFu);

                uint64_t S = resolve_sym(o, r_sym, osecs, &gt, &ok);
                uint64_t dst_off = ts->out_off + r_offset;
                uint64_t P = osecs[ts->out_sec].vaddr + dst_off;
                uint8_t *loc = osecs[ts->out_sec].buf + dst_off;

                switch (r_type) {
                    case 0u: /* R_390_NONE */
                        break;
                    case 3u: /* R_390_16 */
                        wr_be16(loc, (uint16_t)(S + (uint64_t)r_addend));
                        break;
                    case 4u: /* R_390_32 */
                        wr_be32(loc, (uint32_t)(S + (uint64_t)r_addend));
                        break;
                    case 5u: /* R_390_PC32 */
                        wr_be32(loc, (uint32_t)((int64_t)S + r_addend - (int64_t)P));
                        break;
                    case 16u: /* R_390_PC16 */
                        wr_be16(loc, (uint16_t)((int64_t)S + r_addend - (int64_t)P));
                        break;
                    case 17u: /* R_390_PC16DBL */
                        wr_be16(loc, (uint16_t)(((int64_t)S + r_addend - (int64_t)P) >> 1));
                        break;
                    case 19u: /* R_390_PC32DBL */
                    case 20u: /* R_390_PLT32DBL */ {
                        int64_t diff = (int64_t)S + r_addend - (int64_t)P;
                        if ((diff & 1) != 0) {
                            fprintf(stderr, "s390x_ld: odd PC32DBL diff %" PRId64 " in %s\n", diff, o->path);
                            ok = false;
                        }
                        wr_be32(loc, (uint32_t)(diff >> 1));
                        break;
                    }
                    case 22u: /* R_390_64 */
                        wr_be64(loc, S + (uint64_t)r_addend);
                        break;
                    case 23u: /* R_390_PC64 */
                        wr_be64(loc, (uint64_t)((int64_t)S + r_addend - (int64_t)P));
                        break;
                    case 51u: /* R_390_TLS_LE64 (bare-metal single-thread offset) */
                        wr_be64(loc, S + (uint64_t)r_addend);
                        break;
                    default:
                        fprintf(stderr, "s390x_ld: unsupported reloc type %u in %s\n", r_type, o->path);
                        ok = false;
                        break;
                }
            }
        }
    }
    if (!ok) return 1;

    GlobSym *entry = glob_find(&gt, "_start");
    uint64_t entry_va = entry ? (osecs[entry->out_sec].vaddr + entry->out_off) : osecs[OSEC_TEXT].vaddr;

    /* 5. Emit flat ELF64 executable with 1 PT_LOAD segment covering TEXT..BSS */
    uint64_t filesz = (osecs[OSEC_DATA].vaddr + osecs[OSEC_DATA].len) - base_va;
    uint64_t memsz  = (osecs[OSEC_BSS].vaddr  + osecs[OSEC_BSS].len)  - base_va;
    uint64_t file_off = 0x1000u;
    uint8_t *img = (uint8_t *)calloc(1u, (size_t)(file_off + filesz));
    if (!img) abort();

    /* ELF64 header (64 bytes, Big-Endian, EM_S390 = 22) */
    img[0] = 0x7Fu; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 2u;    /* ELFCLASS64 */
    img[5] = 2u;    /* ELFDATA2MSB */
    img[6] = 1u;    /* EV_CURRENT */
    wr_be16(img + 16, 2u);     /* ET_EXEC */
    wr_be16(img + 18, 22u);    /* EM_S390 */
    wr_be32(img + 20, 1u);     /* EV_CURRENT */
    wr_be64(img + 24, entry_va);
    wr_be64(img + 32, 64u);    /* e_phoff */
    wr_be16(img + 52, 64u);    /* e_ehsize */
    wr_be16(img + 54, 56u);    /* e_phentsize */
    wr_be16(img + 56, 1u);     /* e_phnum */

    /* Program header (56 bytes): PT_LOAD RWX */
    uint8_t *ph = img + 64;
    wr_be32(ph + 0,  1u);      /* PT_LOAD */
    wr_be32(ph + 4,  7u);      /* PF_R | PF_W | PF_X */
    wr_be64(ph + 8,  file_off);
    wr_be64(ph + 16, base_va);
    wr_be64(ph + 24, base_va);
    wr_be64(ph + 32, filesz);
    wr_be64(ph + 40, memsz);
    wr_be64(ph + 48, 0x1000u);

    for (int i = 0; i < OSEC_BSS; ++i) {
        if (osecs[i].len > 0u) {
            memcpy(img + file_off + (osecs[i].vaddr - base_va), osecs[i].buf, (size_t)osecs[i].len);
        }
    }

    FILE *of = fopen(out_path, "wb");
    if (!of) {
        fprintf(stderr, "s390x_ld: cannot create '%s': %s\n", out_path, strerror(errno));
        return 1;
    }
    fwrite(img, 1u, (size_t)(file_off + filesz), of);
    fclose(of);
    free(img);
    return 0;
}
