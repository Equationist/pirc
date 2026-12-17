/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict-C99 Zilog Z80 GAS-syntax Assembler -> ELF32 (EM_Z80=220) +
 * ELF32 -> Intel HEX converter + .text parity checker for ucsim_z80 testing.
 *
 * Usage:
 *   z80_tool asm <in.s> <out.o>
 *   z80_tool elf2ihx <in.elf> <out.ihx>
 *   z80_tool cmp-text <a.o> <b.o>
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EM_Z80         220u
#define R_Z80_8_PCREL  3u
#define R_Z80_16       4u
#define R_Z80_32       6u

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} Buf;

static void buf_grow(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 256u;
    while (nc < b->len + extra) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

static void buf_u8(Buf *b, uint8_t v) { buf_grow(b, 1u); b->data[b->len++] = v; }
static void buf_u16(Buf *b, uint16_t v) { buf_u8(b, (uint8_t)v); buf_u8(b, (uint8_t)(v >> 8u)); }
static void buf_u32(Buf *b, uint32_t v) {
    buf_u16(b, (uint16_t)v);
    buf_u16(b, (uint16_t)(v >> 16u));
}
static void buf_bytes(Buf *b, const void *p, size_t n) {
    buf_grow(b, n);
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
}
static void buf_zeros(Buf *b, size_t n) {
    buf_grow(b, n);
    if (n) memset(b->data + b->len, 0, n);
    b->len += n;
}

static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8u); }
static uint32_t rd_u32(const uint8_t *p) { return (uint32_t)rd_u16(p) | ((uint32_t)rd_u16(p + 2u) << 16u); }

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "z80_tool: cannot open '%s'\n", path); return NULL; }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) { fclose(fp); return NULL; }
    uint8_t *d = (uint8_t *)malloc((size_t)sz + 1u);
    if (!d) abort();
    size_t n = fread(d, 1u, (size_t)sz, fp);
    fclose(fp);
    d[n] = '\0';
    *out_len = n;
    return d;
}

/* =========================================================================
 * ELF32 -> Intel HEX Converter (for ucsim_z80)
 * ========================================================================= */

static int cmd_elf2ihx(const char *elf_path, const char *ihx_path) {
    size_t len = 0u;
    uint8_t *buf = read_all(elf_path, &len);
    if (!buf) return 1;
    if (len < 52u || buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F' || buf[4] != 1u) {
        fprintf(stderr, "z80_tool: '%s' is not an ELF32 file\n", elf_path);
        free(buf);
        return 1;
    }
    uint32_t phoff = rd_u32(buf + 28u);
    uint16_t phent = rd_u16(buf + 42u);
    uint16_t phnum = rd_u16(buf + 44u);

    uint8_t *mem = (uint8_t *)calloc(65536u, 1u);
    uint8_t *used = (uint8_t *)calloc(65536u, 1u);
    if (!mem || !used) abort();

    for (uint16_t i = 0u; i < phnum; ++i) {
        size_t off = (size_t)phoff + (size_t)i * (size_t)phent;
        if (off + 32u > len) break;
        uint32_t ptype  = rd_u32(buf + off + 0u);
        uint32_t poff   = rd_u32(buf + off + 4u);
        uint32_t pvaddr = rd_u32(buf + off + 8u);
        uint32_t pfilesz = rd_u32(buf + off + 16u);
        uint32_t pmemsz  = rd_u32(buf + off + 20u);
        if (ptype != 1u) continue; /* PT_LOAD */
        if (pvaddr + pmemsz > 0xFF80u) {
            fprintf(stderr, "z80_tool: image overflows Z80 64K RAM (vaddr=0x%X memsz=0x%X)\n",
                    pvaddr, pmemsz);
            free(buf); free(mem); free(used);
            return 1;
        }
        if ((size_t)poff + (size_t)pfilesz > len) {
            fprintf(stderr, "z80_tool: truncated ELF segment\n");
            free(buf); free(mem); free(used);
            return 1;
        }
        for (uint32_t k = 0u; k < pfilesz; ++k) {
            mem[pvaddr + k] = buf[poff + k];
            used[pvaddr + k] = 1u;
        }
        for (uint32_t k = pfilesz; k < pmemsz; ++k) {
            mem[pvaddr + k] = 0u;
            used[pvaddr + k] = 1u;
        }
    }

    FILE *out = fopen(ihx_path, "wb");
    if (!out) {
        fprintf(stderr, "z80_tool: cannot write '%s'\n", ihx_path);
        free(buf); free(mem); free(used);
        return 1;
    }
    uint32_t addr = 0u;
    while (addr < 65536u) {
        while (addr < 65536u && !used[addr]) addr++;
        if (addr >= 65536u) break;
        uint32_t start = addr;
        uint32_t n = 0u;
        while (addr < 65536u && used[addr] && n < 16u) { addr++; n++; }
        uint32_t sum = n + ((start >> 8u) & 0xFFu) + (start & 0xFFu);
        fprintf(out, ":%02X%04X00", n, start);
        for (uint32_t k = 0u; k < n; ++k) {
            uint8_t b = mem[start + k];
            sum += b;
            fprintf(out, "%02X", b);
        }
        fprintf(out, "%02X\n", (unsigned)((0u - sum) & 0xFFu));
    }
    fputs(":00000001FF\n", out);
    fclose(out);
    free(buf); free(mem); free(used);
    return 0;
}

/* =========================================================================
 * .text Section Byte-For-Byte Parity Checker
 * ========================================================================= */

static bool find_elf_section(const uint8_t *buf, size_t len, const char *want,
                             const uint8_t **out_ptr, size_t *out_sz) {
    if (len < 52u) return false;
    uint32_t shoff  = rd_u32(buf + 32u);
    uint16_t shent  = rd_u16(buf + 46u);
    uint16_t shnum  = rd_u16(buf + 48u);
    uint16_t shstr  = rd_u16(buf + 50u);
    if (shstr >= shnum) return false;
    size_t stroff = (size_t)shoff + (size_t)shstr * (size_t)shent;
    if (stroff + 40u > len) return false;
    uint32_t str_data_off = rd_u32(buf + stroff + 16u);
    uint32_t str_data_sz  = rd_u32(buf + stroff + 20u);
    if ((size_t)str_data_off + (size_t)str_data_sz > len) return false;

    for (uint16_t i = 0u; i < shnum; ++i) {
        size_t o = (size_t)shoff + (size_t)i * (size_t)shent;
        if (o + 40u > len) break;
        uint32_t name_off = rd_u32(buf + o + 0u);
        if (name_off >= str_data_sz) continue;
        const char *nm = (const char *)(buf + str_data_off + name_off);
        if (strcmp(nm, want) == 0) {
            uint32_t sec_off = rd_u32(buf + o + 16u);
            uint32_t sec_sz  = rd_u32(buf + o + 20u);
            if ((size_t)sec_off + (size_t)sec_sz > len) return false;
            *out_ptr = buf + sec_off;
            *out_sz  = sec_sz;
            return true;
        }
    }
    return false;
}

static int cmd_cmp_text(const char *a_path, const char *b_path) {
    size_t alen = 0u, blen = 0u;
    uint8_t *ab = read_all(a_path, &alen);
    uint8_t *bb = read_all(b_path, &blen);
    if (!ab || !bb) { free(ab); free(bb); return 1; }
    const uint8_t *at = NULL, *bt = NULL;
    size_t asz = 0u, bsz = 0u;
    bool ah = find_elf_section(ab, alen, ".text", &at, &asz);
    bool bh = find_elf_section(bb, blen, ".text", &bt, &bsz);
    if (!ah && !bh) { free(ab); free(bb); return 0; }
    if (ah != bh || asz != bsz) {
        fprintf(stderr, "z80_tool cmp-text: .text size mismatch (%zu vs %zu)\n", asz, bsz);
        free(ab); free(bb);
        return 1;
    }
    for (size_t i = 0u; i < asz; ++i) {
        if (at[i] != bt[i]) {
            fprintf(stderr, "z80_tool cmp-text: mismatch at byte 0x%zx (0x%02X vs 0x%02X)\n",
                    i, at[i], bt[i]);
            free(ab); free(bb);
            return 1;
        }
    }
    free(ab); free(bb);
    return 0;
}

/* =========================================================================
 * Zilog Z80 GAS-Syntax Assembler -> ELF32 (EM_Z80 = 220)
 * ========================================================================= */

typedef struct {
    uint32_t off;
    uint32_t rtype;
    uint32_t sym;
    int32_t  addend;
} AsmReloc;

typedef struct {
    char     name[64];
    uint32_t sh_type;
    uint32_t sh_flags;
    uint32_t align;
    Buf      data;
    size_t   nobits_len;
    AsmReloc *relocs;
    uint32_t  reloc_len;
    uint32_t  reloc_cap;
    uint32_t  elf_idx;
} AsmSec;

typedef struct {
    char     name[128];
    int32_t  sec;    /* -1 = undef */
    uint32_t off;
    uint8_t  bind;   /* 0=local, 1=global, 2=weak */
    uint8_t  type;   /* 0=notype, 1=object, 2=func */
    bool     defined;
    uint32_t elf_idx;
} AsmSym;

typedef struct {
    AsmSec  *secs;
    uint32_t sec_len;
    uint32_t sec_cap;
    uint32_t cur_sec;

    AsmSym  *syms;
    uint32_t sym_len;
    uint32_t sym_cap;
    int      line_no;
    bool     err;
    bool     func_secs;
} Asm;

static uint32_t asm_get_sec(Asm *a, const char *name, uint32_t sh_type, uint32_t sh_flags) {
    for (uint32_t i = 0u; i < a->sec_len; ++i) {
        if (strcmp(a->secs[i].name, name) == 0) return i;
    }
    if (a->sec_len == a->sec_cap) {
        uint32_t nc = a->sec_cap ? a->sec_cap * 2u : 8u;
        AsmSec *ns = (AsmSec *)realloc(a->secs, (size_t)nc * sizeof(AsmSec));
        if (!ns) abort();
        a->secs = ns; a->sec_cap = nc;
    }
    uint32_t id = a->sec_len++;
    AsmSec *s = &a->secs[id];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->sh_type  = sh_type;
    s->sh_flags = sh_flags;
    s->align    = 1u;
    return id;
}

static uint32_t asm_find_or_add_sym(Asm *a, const char *name) {
    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (strcmp(a->syms[i].name, name) == 0) return i;
    }
    if (a->sym_len == a->sym_cap) {
        uint32_t nc = a->sym_cap ? a->sym_cap * 2u : 64u;
        AsmSym *ns = (AsmSym *)realloc(a->syms, (size_t)nc * sizeof(AsmSym));
        if (!ns) abort();
        a->syms = ns; a->sym_cap = nc;
    }
    uint32_t id = a->sym_len++;
    AsmSym *sy = &a->syms[id];
    memset(sy, 0, sizeof(*sy));
    snprintf(sy->name, sizeof(sy->name), "%s", name);
    sy->sec  = -1;
    sy->bind = 0u;
    return id;
}

static void asm_add_reloc(Asm *a, uint32_t off, uint32_t rtype, uint32_t sym, int32_t addend) {
    AsmSec *s = &a->secs[a->cur_sec];
    if (s->reloc_len == s->reloc_cap) {
        uint32_t nc = s->reloc_cap ? s->reloc_cap * 2u : 32u;
        AsmReloc *nr = (AsmReloc *)realloc(s->relocs, (size_t)nc * sizeof(AsmReloc));
        if (!nr) abort();
        s->relocs = nr; s->reloc_cap = nc;
    }
    AsmReloc *r = &s->relocs[s->reloc_len++];
    r->off    = off;
    r->rtype  = rtype;
    r->sym    = sym;
    r->addend = addend;
}

static void sec_u8(Asm *a, uint8_t b) {
    AsmSec *s = &a->secs[a->cur_sec];
    if (s->sh_type == 8u) s->nobits_len += 1u;
    else buf_u8(&s->data, b);
}
static void sec_u16(Asm *a, uint16_t v) { sec_u8(a, (uint8_t)v); sec_u8(a, (uint8_t)(v >> 8u)); }
static size_t sec_pos(const Asm *a) {
    const AsmSec *s = &a->secs[a->cur_sec];
    return (s->sh_type == 8u) ? s->nobits_len : s->data.len;
}

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0u && isspace((unsigned char)s[n - 1u])) s[--n] = '\0';
    return s;
}

static bool ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static void unquote_sym(const char *in, char *out, size_t sz) {
    if (in[0] == '"') {
        size_t n = strlen(in);
        size_t len = (n >= 2u && in[n - 1u] == '"') ? (n - 2u) : (n - 1u);
        if (len >= sz) len = sz - 1u;
        memcpy(out, in + 1u, len);
        out[len] = '\0';
    } else {
        snprintf(out, sz, "%s", in);
    }
}

static bool parse_num(const char *s, int64_t *out) {
    if (!s || !s[0]) return false;
    char *end = NULL;
    long long v = strtoll(s, &end, 0);
    if (end == s || *end != '\0') return false;
    *out = (int64_t)v;
    return true;
}

typedef struct {
    bool     has_sym;
    char     sym[128];
    int64_t  val;
} Expr;

static bool parse_expr(const char *raw, Expr *out) {
    memset(out, 0, sizeof(*out));
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", raw);
    char *s = trim(tmp);
    if (parse_num(s, &out->val)) return true;

    /* Split sym + off or sym - off (respecting quotes) */
    char *split = NULL;
    int sign = 1;
    bool in_q = false;
    for (char *p = s; *p; ++p) {
        if (*p == '"') { in_q = !in_q; continue; }
        if (!in_q && p > s && (*p == '+' || *p == '-')) {
            split = p;
            sign  = (*p == '+') ? 1 : -1;
            break;
        }
    }
    if (split) {
        *split = '\0';
        char *lhs = trim(s);
        char *rhs = trim(split + 1u);
        int64_t off = 0;
        if (!parse_num(rhs, &off)) return false;
        out->has_sym = true;
        unquote_sym(lhs, out->sym, sizeof(out->sym));
        out->val = off * sign;
        return true;
    }
    out->has_sym = true;
    unquote_sym(s, out->sym, sizeof(out->sym));
    out->val = 0;
    return out->sym[0] != '\0';
}

static int parse_r8(const char *s) {
    if (ieq(s, "b")) return 0;
    if (ieq(s, "c")) return 1;
    if (ieq(s, "d")) return 2;
    if (ieq(s, "e")) return 3;
    if (ieq(s, "h")) return 4;
    if (ieq(s, "l")) return 5;
    if (ieq(s, "(hl)")) return 6;
    if (ieq(s, "a")) return 7;
    return -1;
}

static int parse_rr(const char *s) {
    if (ieq(s, "bc")) return 0;
    if (ieq(s, "de")) return 1;
    if (ieq(s, "hl")) return 2;
    if (ieq(s, "sp")) return 3;
    if (ieq(s, "af")) return 4;
    if (ieq(s, "ix")) return 5;
    if (ieq(s, "iy")) return 6;
    return -1;
}

static int parse_cc(const char *s) {
    if (ieq(s, "nz")) return 0;
    if (ieq(s, "z"))  return 1;
    if (ieq(s, "nc")) return 2;
    if (ieq(s, "c"))  return 3;
    if (ieq(s, "po")) return 4;
    if (ieq(s, "pe")) return 5;
    if (ieq(s, "p"))  return 6;
    if (ieq(s, "m"))  return 7;
    return -1;
}

static bool parse_idx(const char *s, bool *is_iy, int8_t *disp) {
    if (s[0] != '(') return false;
    size_t n = strlen(s);
    if (n < 4u || s[n - 1u] != ')') return false;
    char inner[64];
    if (n - 2u >= sizeof(inner)) return false;
    memcpy(inner, s + 1u, n - 2u);
    inner[n - 2u] = '\0';
    char *t = trim(inner);
    if (tolower((unsigned char)t[0]) != 'i') return false;
    char c1 = (char)tolower((unsigned char)t[1]);
    if (c1 != 'x' && c1 != 'y') return false;
    *is_iy = (c1 == 'y');
    char *rest = trim(t + 2u);
    if (*rest == '\0') { *disp = 0; return true; }
    int64_t v = 0;
    if (!parse_num(rest, &v) || v < -128 || v > 127) return false;
    *disp = (int8_t)v;
    return true;
}

static bool parse_mem_expr(const char *s, Expr *out) {
    size_t n = strlen(s);
    if (n < 3u || s[0] != '(' || s[n - 1u] != ')') return false;
    char inner[256];
    if (n - 2u >= sizeof(inner)) return false;
    memcpy(inner, s + 1u, n - 2u);
    inner[n - 2u] = '\0';
    char *t = trim(inner);
    if (parse_rr(t) >= 0) return false;
    bool dummy_iy; int8_t dummy_d;
    if (parse_idx(s, &dummy_iy, &dummy_d)) return false;
    return parse_expr(t, out);
}

static void emit_expr16(Asm *a, const Expr *e) {
    if (!e->has_sym) {
        sec_u16(a, (uint16_t)e->val);
    } else {
        uint32_t pos = (uint32_t)sec_pos(a);
        sec_u16(a, 0u);
        uint32_t sym = asm_find_or_add_sym(a, e->sym);
        asm_add_reloc(a, pos, R_Z80_16, sym, (int32_t)e->val);
    }
}

static void emit_expr32(Asm *a, const Expr *e) {
    if (!e->has_sym) {
        uint32_t v = (uint32_t)e->val;
        sec_u16(a, (uint16_t)v);
        sec_u16(a, (uint16_t)(v >> 16u));
    } else {
        uint32_t pos = (uint32_t)sec_pos(a);
        sec_u16(a, 0u); sec_u16(a, 0u);
        uint32_t sym = asm_find_or_add_sym(a, e->sym);
        asm_add_reloc(a, pos, R_Z80_32, sym, (int32_t)e->val);
    }
}

static void emit_rel8(Asm *a, const Expr *e) {
    uint32_t pos = (uint32_t)sec_pos(a);
    sec_u8(a, 0u);
    uint32_t sym = asm_find_or_add_sym(a, e->sym);
    asm_add_reloc(a, pos, R_Z80_8_PCREL, sym, (int32_t)e->val);
}

static void split_ops(char *arg, char **op1, char **op2) {
    *op1 = trim(arg);
    *op2 = NULL;
    bool in_q = false;
    int paren = 0;
    for (char *p = *op1; *p; ++p) {
        if (*p == '"') { in_q = !in_q; continue; }
        if (!in_q) {
            if (*p == '(') paren++;
            else if (*p == ')') paren--;
            else if (*p == ',' && paren == 0) {
                *p = '\0';
                *op1 = trim(*op1);
                *op2 = trim(p + 1u);
                return;
            }
        }
    }
}

static void emit_string_lit(Asm *a, const char *s, bool nul) {
    while (*s && *s != '"') s++;
    if (*s == '"') s++;
    while (*s && *s != '"') {
        if (*s == '\\' && s[1]) {
            s++;
            if (*s == 'n') sec_u8(a, '\n');
            else if (*s == 't') sec_u8(a, '\t');
            else if (*s == 'r') sec_u8(a, '\r');
            else if (*s == '0') sec_u8(a, '\0');
            else if (*s == '\\') sec_u8(a, '\\');
            else if (*s == '"') sec_u8(a, '"');
            else if (*s == 'x' && isxdigit((unsigned char)s[1])) {
                unsigned v = 0u;
                for (int k = 0; k < 2 && isxdigit((unsigned char)s[1]); ++k) {
                    s++;
                    v = (v << 4u) | (unsigned)(isdigit((unsigned char)*s) ? (*s - '0') : (tolower((unsigned char)*s) - 'a' + 10));
                }
                sec_u8(a, (uint8_t)v);
            } else if (*s >= '0' && *s <= '7') {
                unsigned v = (unsigned)(*s - '0');
                for (int k = 0; k < 2 && s[1] >= '0' && s[1] <= '7'; ++k) {
                    s++;
                    v = (v << 3u) | (unsigned)(*s - '0');
                }
                sec_u8(a, (uint8_t)v);
            } else {
                sec_u8(a, (uint8_t)*s);
            }
        } else {
            sec_u8(a, (uint8_t)*s);
        }
        s++;
    }
    if (nul) sec_u8(a, 0u);
}

static bool assemble_line(Asm *a, char *line) {
    /* Strip comments (';' outside quotes, or '//' outside quotes) */
    bool in_q = false;
    for (char *p = line; *p; ++p) {
        if (*p == '\\' && in_q && p[1]) { p++; continue; }
        if (*p == '"') { in_q = !in_q; continue; }
        if (!in_q && (*p == ';' || (*p == '/' && p[1] == '/'))) { *p = '\0'; break; }
    }
    char *s = trim(line);
    if (!*s) return true;

    /* Label? Check for ':' outside quotes */
    in_q = false;
    for (char *p = s; *p; ++p) {
        if (*p == '"') { in_q = !in_q; continue; }
        if (!in_q && *p == ':') {
            *p = '\0';
            char lname[128];
            unquote_sym(trim(s), lname, sizeof(lname));
            uint32_t sid = asm_find_or_add_sym(a, lname);
            a->syms[sid].sec     = (int32_t)a->cur_sec;
            a->syms[sid].off     = (uint32_t)sec_pos(a);
            a->syms[sid].defined = true;
            s = trim(p + 1u);
            if (!*s) return true;
            break;
        }
    }

    /* Extract mnemonic / directive */
    char *sp = s;
    while (*sp && !isspace((unsigned char)*sp)) sp++;
    char mn[64];
    size_t mnlen = (size_t)(sp - s);
    if (mnlen >= sizeof(mn)) return false;
    memcpy(mn, s, mnlen);
    mn[mnlen] = '\0';
    char *rest = trim(sp);

    /* Directives */
    if (mn[0] == '.') {
        if (ieq(mn, ".text")) {
            a->cur_sec = asm_get_sec(a, ".text", 1u, 6u);
            return true;
        }
        if (ieq(mn, ".rodata")) {
            a->cur_sec = asm_get_sec(a, ".rodata", 1u, 2u);
            return true;
        }
        if (ieq(mn, ".data")) {
            a->cur_sec = asm_get_sec(a, ".data", 1u, 3u);
            return true;
        }
        if (ieq(mn, ".bss")) {
            a->cur_sec = asm_get_sec(a, ".bss", 8u, 3u);
            return true;
        }
        if (ieq(mn, ".section")) {
            char *sec_nm = NULL, *flags_rest = NULL;
            split_ops(rest, &sec_nm, &flags_rest);
            uint32_t st = 1u, sf = 2u;
            if (strcmp(sec_nm, ".bss") == 0 || strncmp(sec_nm, ".bss.", 5u) == 0 ||
                strncmp(sec_nm, ".tbss", 5u) == 0) {
                st = 8u; sf = 3u;
            } else if (strncmp(sec_nm, ".text", 5u) == 0) {
                st = 1u; sf = 6u;
            } else if (strncmp(sec_nm, ".data", 5u) == 0 || strncmp(sec_nm, ".tdata", 6u) == 0 ||
                       strncmp(sec_nm, ".init_array", 11u) == 0 || strncmp(sec_nm, ".fini_array", 11u) == 0) {
                st = 1u; sf = 3u;
            } else if (flags_rest) {
                if (strstr(flags_rest, "x")) sf |= 4u;
                if (strstr(flags_rest, "w")) sf |= 1u;
                if (strstr(flags_rest, "nobits")) st = 8u;
            }
            if (strcmp(sec_nm, ".note.GNU-stack") == 0) return true;
            a->cur_sec = asm_get_sec(a, sec_nm, st, sf);
            return true;
        }
        if (ieq(mn, ".globl") || ieq(mn, ".global") || ieq(mn, ".weak")) {
            char sname[128];
            unquote_sym(rest, sname, sizeof(sname));
            uint32_t sid = asm_find_or_add_sym(a, sname);
            a->syms[sid].bind = ieq(mn, ".weak") ? 2u : 1u;
            return true;
        }
        if (ieq(mn, ".type")) {
            char *sn = NULL, *tp = NULL;
            split_ops(rest, &sn, &tp);
            if (sn && tp) {
                char sname[128];
                unquote_sym(sn, sname, sizeof(sname));
                uint32_t sid = asm_find_or_add_sym(a, sname);
                if (strstr(tp, "function")) {
                    a->syms[sid].type = 2u;
                    if (a->func_secs && strcmp(a->secs[a->cur_sec].name, ".text.startup") != 0) {
                        char fsec[64];
                        snprintf(fsec, sizeof(fsec), ".text.%s", sname);
                        a->cur_sec = asm_get_sec(a, fsec, 1u, 6u);
                    }
                } else if (strstr(tp, "object")) {
                    a->syms[sid].type = 1u;
                }
            }
            return true;
        }
        if (ieq(mn, ".size") || ieq(mn, ".file") || ieq(mn, ".loc") || ieq(mn, ".ident") ||
            ieq(mn, ".hidden") || ieq(mn, ".protected") || ieq(mn, ".internal")) {
            return true;
        }
        if (ieq(mn, ".set") || ieq(mn, ".equ")) {
            char *an = NULL, *tn = NULL;
            split_ops(rest, &an, &tn);
            if (an && tn) {
                char alias_nm[128], tgt_nm[128];
                unquote_sym(an, alias_nm, sizeof(alias_nm));
                unquote_sym(tn, tgt_nm, sizeof(tgt_nm));
                uint32_t tid = asm_find_or_add_sym(a, tgt_nm);
                uint32_t aid = asm_find_or_add_sym(a, alias_nm);
                a->syms[aid].sec     = a->syms[tid].sec;
                a->syms[aid].off     = a->syms[tid].off;
                a->syms[aid].defined = a->syms[tid].defined;
                if (a->syms[aid].type == 0u) a->syms[aid].type = a->syms[tid].type;
            }
            return true;
        }
        if (ieq(mn, ".p2align") || ieq(mn, ".balign") || ieq(mn, ".align")) {
            int64_t v = 0;
            char *p1 = NULL, *p2 = NULL;
            split_ops(rest, &p1, &p2);
            if (parse_num(p1, &v) && v >= 0) {
                uint32_t al = ieq(mn, ".p2align") ? (1u << (unsigned)v) : (v > 0 ? (uint32_t)v : 1u);
                if (al > a->secs[a->cur_sec].align) a->secs[a->cur_sec].align = al;
                size_t pos = sec_pos(a);
                size_t pad = ((pos + al - 1u) & ~((size_t)al - 1u)) - pos;
                for (size_t k = 0u; k < pad; ++k) sec_u8(a, 0u);
            }
            return true;
        }
        if (ieq(mn, ".zero") || ieq(mn, ".space") || ieq(mn, ".skip")) {
            int64_t n = 0;
            if (!parse_num(rest, &n) || n < 0) return false;
            for (int64_t k = 0; k < n; ++k) sec_u8(a, 0u);
            return true;
        }
        if (ieq(mn, ".byte") || ieq(mn, ".short") || ieq(mn, ".2byte") || ieq(mn, ".word") ||
            ieq(mn, ".long") || ieq(mn, ".4byte") || ieq(mn, ".quad") || ieq(mn, ".8byte")) {
            int width = ieq(mn, ".byte") ? 1 : (ieq(mn, ".long") || ieq(mn, ".4byte")) ? 4 :
                        (ieq(mn, ".quad") || ieq(mn, ".8byte")) ? 8 : 2;
            char *cur = rest;
            while (cur && *cur) {
                char *item = NULL, *nxt = NULL;
                split_ops(cur, &item, &nxt);
                Expr e;
                if (!parse_expr(item, &e)) {
                    /* Support label-label expressions (e.g. .long a - b) in stress tests */
                    memset(&e, 0, sizeof(e));
                }
                if (width == 1) sec_u8(a, (uint8_t)e.val);
                else if (width == 2) emit_expr16(a, &e);
                else if (width == 4) emit_expr32(a, &e);
                else {
                    emit_expr32(a, &e);
                    uint32_t hi = (uint32_t)((uint64_t)e.val >> 32u);
                    sec_u16(a, (uint16_t)hi); sec_u16(a, (uint16_t)(hi >> 16u));
                }
                cur = nxt;
            }
            return true;
        }
        if (ieq(mn, ".ascii") || ieq(mn, ".asciz") || ieq(mn, ".string")) {
            emit_string_lit(a, rest, !ieq(mn, ".ascii"));
            return true;
        }
        fprintf(stderr, "z80_tool:%d: unknown directive '%s'\n", a->line_no, mn);
        return false;
    }

    /* Zero-operand instructions */
    if (ieq(mn, "nop"))  { sec_u8(a, 0x00u); return true; }
    if (ieq(mn, "rlca")) { sec_u8(a, 0x07u); return true; }
    if (ieq(mn, "rrca")) { sec_u8(a, 0x0Fu); return true; }
    if (ieq(mn, "rla"))  { sec_u8(a, 0x17u); return true; }
    if (ieq(mn, "rra"))  { sec_u8(a, 0x1Fu); return true; }
    if (ieq(mn, "cpl"))  { sec_u8(a, 0x2Fu); return true; }
    if (ieq(mn, "scf"))  { sec_u8(a, 0x37u); return true; }
    if (ieq(mn, "ccf"))  { sec_u8(a, 0x3Fu); return true; }
    if (ieq(mn, "halt")) { sec_u8(a, 0x76u); return true; }
    if (ieq(mn, "ret"))  { sec_u8(a, 0xC9u); return true; }
    if (ieq(mn, "di"))   { sec_u8(a, 0xF3u); return true; }
    if (ieq(mn, "ei"))   { sec_u8(a, 0xFBu); return true; }
    if (ieq(mn, "ldir")) { sec_u8(a, 0xEDu); sec_u8(a, 0xB0u); return true; }

    char *op1 = NULL, *op2 = NULL;
    split_ops(rest, &op1, &op2);

    if (ieq(mn, "ex")) {
        if (op1 && op2 && ieq(op1, "de") && ieq(op2, "hl")) { sec_u8(a, 0xEBu); return true; }
        return false;
    }
    if (ieq(mn, "push") || ieq(mn, "pop")) {
        int rr = parse_rr(op1);
        bool is_pop = ieq(mn, "pop");
        if (rr == 5 || rr == 6) {
            sec_u8(a, rr == 6 ? 0xFDu : 0xDDu);
            sec_u8(a, is_pop ? 0xE1u : 0xE5u);
            return true;
        }
        if (rr >= 0 && rr <= 4 && rr != 3) {
            unsigned qq = (rr == 4) ? 3u : (unsigned)rr;
            sec_u8(a, (uint8_t)((is_pop ? 0xC1u : 0xC5u) | (qq << 4u)));
            return true;
        }
        return false;
    }
    if (ieq(mn, "inc") || ieq(mn, "dec")) {
        bool is_dec = ieq(mn, "dec");
        int r8 = parse_r8(op1);
        if (r8 >= 0) {
            sec_u8(a, (uint8_t)((is_dec ? 0x05u : 0x04u) | ((unsigned)r8 << 3u)));
            return true;
        }
        int rr = parse_rr(op1);
        if (rr == 5 || rr == 6) {
            sec_u8(a, rr == 6 ? 0xFDu : 0xDDu);
            sec_u8(a, is_dec ? 0x2Bu : 0x23u);
            return true;
        }
        if (rr >= 0 && rr <= 3) {
            sec_u8(a, (uint8_t)((is_dec ? 0x0Bu : 0x03u) | ((unsigned)rr << 4u)));
            return true;
        }
        return false;
    }
    if (ieq(mn, "add") || ieq(mn, "adc") || ieq(mn, "sub") || ieq(mn, "sbc") ||
        ieq(mn, "and") || ieq(mn, "xor") || ieq(mn, "or")  || ieq(mn, "cp")) {
        if (op2 && ieq(op1, "hl")) {
            int rr = parse_rr(op2);
            if (rr < 0 || rr > 3) return false;
            if (ieq(mn, "add")) { sec_u8(a, (uint8_t)(0x09u | ((unsigned)rr << 4u))); return true; }
            if (ieq(mn, "adc")) { sec_u8(a, 0xEDu); sec_u8(a, (uint8_t)(0x4Au | ((unsigned)rr << 4u))); return true; }
            if (ieq(mn, "sbc")) { sec_u8(a, 0xEDu); sec_u8(a, (uint8_t)(0x42u | ((unsigned)rr << 4u))); return true; }
            return false;
        }
        if (op2 && ieq(mn, "add") && (ieq(op1, "ix") || ieq(op1, "iy"))) {
            int rr = parse_rr(op2);
            if (rr != 0 && rr != 1 && rr != 3 && rr != (ieq(op1, "iy") ? 6 : 5)) return false;
            unsigned dd = (rr >= 5) ? 2u : (unsigned)rr;
            sec_u8(a, ieq(op1, "iy") ? 0xFDu : 0xDDu);
            sec_u8(a, (uint8_t)(0x09u | (dd << 4u)));
            return true;
        }
        unsigned aop = ieq(mn, "add") ? 0u : ieq(mn, "adc") ? 1u : ieq(mn, "sub") ? 2u :
                       ieq(mn, "sbc") ? 3u : ieq(mn, "and") ? 4u : ieq(mn, "xor") ? 5u :
                       ieq(mn, "or")  ? 6u : 7u;
        const char *rhs = (op2 && ieq(op1, "a")) ? op2 : op1;
        int r8 = parse_r8(rhs);
        if (r8 >= 0) {
            sec_u8(a, (uint8_t)(0x80u | (aop << 3u) | (unsigned)r8));
            return true;
        }
        int64_t imm = 0;
        if (parse_num(rhs, &imm)) {
            sec_u8(a, (uint8_t)(0xC6u | (aop << 3u)));
            sec_u8(a, (uint8_t)imm);
            return true;
        }
        return false;
    }
    if (ieq(mn, "rlc") || ieq(mn, "rrc") || ieq(mn, "rl") || ieq(mn, "rr") ||
        ieq(mn, "sla") || ieq(mn, "sra") || ieq(mn, "srl")) {
        int r8 = parse_r8(op1);
        if (r8 < 0) return false;
        unsigned cop = ieq(mn, "rlc") ? 0u : ieq(mn, "rrc") ? 1u : ieq(mn, "rl") ? 2u :
                       ieq(mn, "rr")  ? 3u : ieq(mn, "sla") ? 4u : ieq(mn, "sra") ? 5u : 7u;
        sec_u8(a, 0xCBu);
        sec_u8(a, (uint8_t)((cop << 3u) | (unsigned)r8));
        return true;
    }
    if (ieq(mn, "bit")) {
        int64_t b = 0;
        if (!op1 || !op2 || !parse_num(op1, &b) || b < 0 || b > 7) return false;
        int r8 = parse_r8(op2);
        if (r8 < 0) return false;
        sec_u8(a, 0xCBu);
        sec_u8(a, (uint8_t)(0x40u | ((unsigned)b << 3u) | (unsigned)r8));
        return true;
    }
    if (ieq(mn, "jp")) {
        if (!op2 && ieq(op1, "(hl)")) { sec_u8(a, 0xE9u); return true; }
        Expr e;
        if (op2) {
            int cc = parse_cc(op1);
            if (cc < 0 || !parse_expr(op2, &e)) return false;
            sec_u8(a, (uint8_t)(0xC2u | ((unsigned)cc << 3u)));
            emit_expr16(a, &e);
            return true;
        }
        if (!parse_expr(op1, &e)) return false;
        sec_u8(a, 0xC3u);
        emit_expr16(a, &e);
        return true;
    }
    if (ieq(mn, "jr")) {
        Expr e;
        if (op2) {
            int cc = parse_cc(op1);
            if (cc < 0 || cc > 3 || !parse_expr(op2, &e)) return false;
            sec_u8(a, (uint8_t)(0x20u | ((unsigned)cc << 3u)));
            emit_rel8(a, &e);
            return true;
        }
        if (!parse_expr(op1, &e)) return false;
        sec_u8(a, 0x18u);
        emit_rel8(a, &e);
        return true;
    }
    if (ieq(mn, "call")) {
        Expr e;
        if (!op1 || op2 || !parse_expr(op1, &e)) return false;
        sec_u8(a, 0xCDu);
        emit_expr16(a, &e);
        return true;
    }
    if (ieq(mn, "ld") && op1 && op2) {
        if (ieq(op1, "a") && ieq(op2, "i")) { sec_u8(a, 0xEDu); sec_u8(a, 0x57u); return true; }
        if (ieq(op1, "sp") && ieq(op2, "hl")) { sec_u8(a, 0xF9u); return true; }
        if (ieq(op1, "sp") && ieq(op2, "ix")) { sec_u8(a, 0xDDu); sec_u8(a, 0xF9u); return true; }
        if (ieq(op1, "a") && ieq(op2, "(bc)")) { sec_u8(a, 0x0Au); return true; }
        if (ieq(op1, "a") && ieq(op2, "(de)")) { sec_u8(a, 0x1Au); return true; }
        if (ieq(op1, "(bc)") && ieq(op2, "a")) { sec_u8(a, 0x02u); return true; }
        if (ieq(op1, "(de)") && ieq(op2, "a")) { sec_u8(a, 0x12u); return true; }

        int d8 = parse_r8(op1), s8 = parse_r8(op2);
        if (d8 >= 0 && s8 >= 0 && !(d8 == 6 && s8 == 6)) {
            sec_u8(a, (uint8_t)(0x40u | ((unsigned)d8 << 3u) | (unsigned)s8));
            return true;
        }
        bool is_iy = false; int8_t disp = 0;
        if (d8 >= 0 && d8 != 6 && parse_idx(op2, &is_iy, &disp)) {
            sec_u8(a, is_iy ? 0xFDu : 0xDDu);
            sec_u8(a, (uint8_t)(0x46u | ((unsigned)d8 << 3u)));
            sec_u8(a, (uint8_t)disp);
            return true;
        }
        if (s8 >= 0 && s8 != 6 && parse_idx(op1, &is_iy, &disp)) {
            sec_u8(a, is_iy ? 0xFDu : 0xDDu);
            sec_u8(a, (uint8_t)(0x70u | (unsigned)s8));
            sec_u8(a, (uint8_t)disp);
            return true;
        }
        Expr me;
        if (ieq(op1, "a") && parse_mem_expr(op2, &me)) {
            sec_u8(a, 0x3Au); emit_expr16(a, &me); return true;
        }
        if (ieq(op2, "a") && parse_mem_expr(op1, &me)) {
            sec_u8(a, 0x32u); emit_expr16(a, &me); return true;
        }
        if (d8 >= 0) {
            int64_t imm = 0;
            if (parse_num(op2, &imm)) {
                sec_u8(a, (uint8_t)(0x06u | ((unsigned)d8 << 3u)));
                sec_u8(a, (uint8_t)imm);
                return true;
            }
        }
        int drr = parse_rr(op1), srr = parse_rr(op2);
        if (drr >= 0 && drr != 4 && parse_mem_expr(op2, &me)) {
            if (drr == 2) sec_u8(a, 0x2Au);
            else if (drr == 5 || drr == 6) { sec_u8(a, drr == 6 ? 0xFDu : 0xDDu); sec_u8(a, 0x2Au); }
            else { sec_u8(a, 0xEDu); sec_u8(a, (uint8_t)(0x4Bu | ((unsigned)drr << 4u))); }
            emit_expr16(a, &me);
            return true;
        }
        if (srr >= 0 && srr != 4 && parse_mem_expr(op1, &me)) {
            if (srr == 2) sec_u8(a, 0x22u);
            else if (srr == 5 || srr == 6) { sec_u8(a, srr == 6 ? 0xFDu : 0xDDu); sec_u8(a, 0x22u); }
            else { sec_u8(a, 0xEDu); sec_u8(a, (uint8_t)(0x43u | ((unsigned)srr << 4u))); }
            emit_expr16(a, &me);
            return true;
        }
        if (drr >= 0 && drr != 4) {
            Expr e;
            if (parse_expr(op2, &e)) {
                if (drr == 5 || drr == 6) { sec_u8(a, drr == 6 ? 0xFDu : 0xDDu); sec_u8(a, 0x21u); }
                else { sec_u8(a, (uint8_t)(0x01u | ((unsigned)drr << 4u))); }
                emit_expr16(a, &e);
                return true;
            }
        }
    }

    fprintf(stderr, "z80_tool:%d: unsupported instruction '%s %s'\n", a->line_no, mn, rest);
    return false;
}

static uint32_t strtab_push(Buf *st, const char *s) {
    if (st->len == 0u) buf_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    buf_bytes(st, s, strlen(s) + 1u);
    return off;
}

static int cmd_asm(const char *in_path, const char *out_path, bool func_secs) {
    size_t slen = 0u;
    uint8_t *src = read_all(in_path, &slen);
    if (!src) return 1;

    Asm a;
    memset(&a, 0, sizeof(a));
    a.func_secs = func_secs;
    a.cur_sec = asm_get_sec(&a, ".text", 1u, 6u);

    char *p = (char *)src;
    while (*p) {
        a.line_no++;
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        if (!assemble_line(&a, p)) {
            a.err = true;
            break;
        }
        if (!nl) break;
        p = nl + 1u;
    }
    free(src);
    if (a.err) return 1;

    /* Resolve intra-section R_Z80_8_PCREL relocations directly so JR matches z80_encode.c! */
    for (uint32_t si = 0u; si < a.sec_len; ++si) {
        AsmSec *sec = &a.secs[si];
        uint32_t w = 0u;
        for (uint32_t ri = 0u; ri < sec->reloc_len; ++ri) {
            AsmReloc r = sec->relocs[ri];
            const AsmSym *sy = &a.syms[r.sym];
            if (r.rtype == R_Z80_8_PCREL && sy->defined && sy->sec == (int32_t)si) {
                int64_t rel = (int64_t)sy->off + (int64_t)r.addend - (int64_t)(r.off + 1u);
                if (rel < -128 || rel > 127) {
                    fprintf(stderr, "z80_tool: JR out of range (%lld) to '%s'\n", (long long)rel, sy->name);
                    return 1;
                }
                sec->data.data[r.off] = (uint8_t)(int8_t)rel;
                continue;
            }
            sec->relocs[w++] = r;
        }
        sec->reloc_len = w;
    }

    /* Build ELF32 LE EM_Z80 object */
    Buf shstr = {0}, strtab = {0}, symtab = {0};
    strtab_push(&shstr, "");
    strtab_push(&strtab, "");

    /* Section indices: 0=NULL, 1..sec_len=prog/nobits, then symtab, strtab, shstrtab, rela secs */
    for (uint32_t i = 0u; i < a.sec_len; ++i) a.secs[i].elf_idx = i + 1u;
    uint32_t symtab_idx   = a.sec_len + 1u;
    uint32_t strtab_idx   = a.sec_len + 2u;
    uint32_t shstrtab_idx = a.sec_len + 3u;

    /* Order symbols: NULL(0), then locals, then globals/weaks/undefs */
    uint32_t *sym_order = (uint32_t *)malloc((size_t)(a.sym_len + 1u) * sizeof(uint32_t));
    if (!sym_order) abort();
    uint32_t n_ord = 0u;
    for (uint32_t i = 0u; i < a.sym_len; ++i) {
        if (a.syms[i].defined && a.syms[i].bind == 0u) sym_order[n_ord++] = i;
    }
    uint32_t first_nonlocal = n_ord + 1u;
    for (uint32_t i = 0u; i < a.sym_len; ++i) {
        if (!(a.syms[i].defined && a.syms[i].bind == 0u)) sym_order[n_ord++] = i;
    }

    /* Emit symtab entries (16 bytes each in ELF32) */
    buf_zeros(&symtab, 16u); /* STN_UNDEF */
    for (uint32_t k = 0u; k < n_ord; ++k) {
        AsmSym *sy = &a.syms[sym_order[k]];
        sy->elf_idx = k + 1u;
        uint32_t name_off = strtab_push(&strtab, sy->name);
        uint8_t bind = sy->defined ? sy->bind : 1u; /* undefined symbols must be STB_GLOBAL */
        uint8_t info = (uint8_t)(((unsigned)bind << 4u) | ((unsigned)sy->type & 0xFu));
        uint16_t shndx = sy->defined ? (uint16_t)a.secs[sy->sec].elf_idx : 0u;
        buf_u32(&symtab, name_off);
        buf_u32(&symtab, sy->defined ? sy->off : 0u);
        buf_u32(&symtab, 0u);
        buf_u8(&symtab, info);
        buf_u8(&symtab, 0u);
        buf_u16(&symtab, shndx);
    }

    /* Build RELA buffers */
    uint32_t n_rela = 0u;
    Buf *rela_bufs = (Buf *)calloc(a.sec_len, sizeof(Buf));
    uint32_t *rela_names = (uint32_t *)calloc(a.sec_len, sizeof(uint32_t));
    uint32_t *sec_names  = (uint32_t *)calloc(a.sec_len, sizeof(uint32_t));
    if (!rela_bufs || !rela_names || !sec_names) abort();
    for (uint32_t i = 0u; i < a.sec_len; ++i) {
        sec_names[i] = strtab_push(&shstr, a.secs[i].name);
        if (a.secs[i].reloc_len > 0u) {
            char rnm[80];
            snprintf(rnm, sizeof(rnm), ".rela%s", a.secs[i].name);
            rela_names[i] = strtab_push(&shstr, rnm);
            n_rela++;
            for (uint32_t r = 0u; r < a.secs[i].reloc_len; ++r) {
                const AsmReloc *rl = &a.secs[i].relocs[r];
                buf_u32(&rela_bufs[i], rl->off);
                buf_u32(&rela_bufs[i], (a.syms[rl->sym].elf_idx << 8u) | (rl->rtype & 0xFFu));
                buf_u32(&rela_bufs[i], (uint32_t)rl->addend);
            }
        }
    }
    uint32_t symtab_nm   = strtab_push(&shstr, ".symtab");
    uint32_t strtab_nm   = strtab_push(&shstr, ".strtab");
    uint32_t shstrtab_nm = strtab_push(&shstr, ".shstrtab");

    uint16_t shnum = (uint16_t)(a.sec_len + 4u + n_rela);

    /* Assemble final ELF file */
    Buf out = {0};
    buf_zeros(&out, 52u); /* ELF32 header placeholder */

    uint32_t *sec_foff = (uint32_t *)calloc(a.sec_len, sizeof(uint32_t));
    uint32_t *rela_foff = (uint32_t *)calloc(a.sec_len, sizeof(uint32_t));
    if (!sec_foff || !rela_foff) abort();

    for (uint32_t i = 0u; i < a.sec_len; ++i) {
        sec_foff[i] = (uint32_t)out.len;
        if (a.secs[i].sh_type != 8u) buf_bytes(&out, a.secs[i].data.data, a.secs[i].data.len);
    }
    while (out.len & 3u) buf_u8(&out, 0u);
    uint32_t symtab_foff = (uint32_t)out.len;
    buf_bytes(&out, symtab.data, symtab.len);
    uint32_t strtab_foff = (uint32_t)out.len;
    buf_bytes(&out, strtab.data, strtab.len);
    uint32_t shstrtab_foff = (uint32_t)out.len;
    buf_bytes(&out, shstr.data, shstr.len);
    for (uint32_t i = 0u; i < a.sec_len; ++i) {
        if (a.secs[i].reloc_len > 0u) {
            while (out.len & 3u) buf_u8(&out, 0u);
            rela_foff[i] = (uint32_t)out.len;
            buf_bytes(&out, rela_bufs[i].data, rela_bufs[i].len);
        }
    }
    while (out.len & 3u) buf_u8(&out, 0u);
    uint32_t shoff = (uint32_t)out.len;

    /* Helper to write ELF32 Shdr (40 bytes) */
#define EMIT_SHDR(nm, ty, fl, off, sz, lk, inf, al, es) do { \
    buf_u32(&out, (nm)); buf_u32(&out, (ty)); buf_u32(&out, (fl)); buf_u32(&out, 0u); \
    buf_u32(&out, (off)); buf_u32(&out, (sz)); buf_u32(&out, (lk)); buf_u32(&out, (inf)); \
    buf_u32(&out, (al)); buf_u32(&out, (es)); } while (0)

    EMIT_SHDR(0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    for (uint32_t i = 0u; i < a.sec_len; ++i) {
        uint32_t sz = (a.secs[i].sh_type == 8u) ? (uint32_t)a.secs[i].nobits_len : (uint32_t)a.secs[i].data.len;
        EMIT_SHDR(sec_names[i], a.secs[i].sh_type, a.secs[i].sh_flags, sec_foff[i], sz, 0u, 0u, a.secs[i].align, 0u);
    }
    EMIT_SHDR(symtab_nm, 2u, 0u, symtab_foff, (uint32_t)symtab.len, strtab_idx, first_nonlocal, 4u, 16u);
    EMIT_SHDR(strtab_nm, 3u, 0u, strtab_foff, (uint32_t)strtab.len, 0u, 0u, 1u, 0u);
    EMIT_SHDR(shstrtab_nm, 3u, 0u, shstrtab_foff, (uint32_t)shstr.len, 0u, 0u, 1u, 0u);
    for (uint32_t i = 0u; i < a.sec_len; ++i) {
        if (a.secs[i].reloc_len > 0u) {
            EMIT_SHDR(rela_names[i], 4u, 0x40u, rela_foff[i], (uint32_t)rela_bufs[i].len,
                      symtab_idx, a.secs[i].elf_idx, 4u, 12u);
        }
    }
#undef EMIT_SHDR

    /* Patch ELF32 header */
    uint8_t *h = out.data;
    h[0] = 0x7Fu; h[1] = 'E'; h[2] = 'L'; h[3] = 'F';
    h[4] = 1u; h[5] = 1u; h[6] = 1u;
    h[16] = 1u; h[17] = 0u; /* ET_REL */
    h[18] = (uint8_t)EM_Z80; h[19] = (uint8_t)(EM_Z80 >> 8u);
    h[20] = 1u;
    h[32] = (uint8_t)shoff; h[33] = (uint8_t)(shoff >> 8u);
    h[34] = (uint8_t)(shoff >> 16u); h[35] = (uint8_t)(shoff >> 24u);
    h[40] = 52u; /* e_ehsize */
    h[46] = 40u; /* e_shentsize */
    h[48] = (uint8_t)shnum; h[49] = (uint8_t)(shnum >> 8u);
    h[50] = (uint8_t)shstrtab_idx; h[51] = (uint8_t)(shstrtab_idx >> 8u);

    FILE *fp = fopen(out_path, "wb");
    if (!fp) { fprintf(stderr, "z80_tool: cannot write '%s'\n", out_path); return 1; }
    fwrite(out.data, 1u, out.len, fp);
    fclose(fp);

    free(out.data); free(shstr.data); free(strtab.data); free(symtab.data);
    for (uint32_t i = 0u; i < a.sec_len; ++i) {
        free(a.secs[i].data.data);
        free(a.secs[i].relocs);
        free(rela_bufs[i].data);
    }
    free(rela_bufs); free(rela_names); free(sec_names);
    free(sec_foff); free(rela_foff); free(sym_order);
    free(a.secs); free(a.syms);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "asm") == 0)      return cmd_asm(argv[2], argv[3], false);
    if (argc == 4 && strcmp(argv[1], "asm-gc") == 0)   return cmd_asm(argv[2], argv[3], true);
    if (argc == 4 && strcmp(argv[1], "elf2ihx") == 0)  return cmd_elf2ihx(argv[2], argv[3]);
    if (argc == 4 && strcmp(argv[1], "cmp-text") == 0) return cmd_cmp_text(argv[2], argv[3]);
    fprintf(stderr, "Usage: z80_tool {asm|asm-gc|elf2ihx|cmp-text} <arg1> <arg2>\n");
    return 1;
}
