/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict-C99 MOS 6502 / WDC 65C02 / WDC 65816:
 *   1. Two-pass assembler + symbol-level GC linker (for .s / .S files)
 *   2. Direct ELF32 (EM_MOS = 6502) executable loader (for pirc -c + pirld!)
 *   3. Exact MOS 6502 / WDC 65C02 / WDC 65816 CPU simulator
 *
 * MMIO map (flat 64 KiB Bank 0 memory):
 *   $0000-$00FF : Zero Page / Direct Page
 *   $0100-$01FF : 6502/65C02 hardware stack ($0100-$03FF on 65816 native)
 *   $0400-$FBFF : Linked .text, .rodata, .data, .bss, and software stack (down from $FC00)
 *   $FFF0 (W)   : putc to stdout
 *   $FFF1 (W)   : clean exit(byte)
 *   $FFF2 (W)   : trap exit(132)
 *   BRK ($00)   : trap exit(132)
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    CPU_6502 = 0,
    CPU_65C02,
    CPU_65816
} CpuMode;

typedef enum {
    SEC_TEXT = 0,
    SEC_RODATA,
    SEC_DATA,
    SEC_BSS
} SecKind;

typedef enum {
    AM_IMP = 0,
    AM_ACC,
    AM_IMM,
    AM_IMM_LO,
    AM_IMM_HI,
    AM_ZP,
    AM_ZPX,
    AM_ABS,
    AM_ABSX,
    AM_ABSY,
    AM_IND,
    AM_INDX_ABS, /* (abs,X) for JMP/JSR */
    AM_INDZP,    /* (zp) 65C02/65816 */
    AM_INDY,     /* (zp),Y */
    AM_REL8,
    AM_REL16
} AddrMode;

typedef struct {
    char    *name;
    int      file_id;   /* >=0 for file-local (.L* or non-global), -1 for global */
    bool     is_global;
    bool     is_weak;
    bool     defined;
    int      chunk_id;  /* owning GC chunk */
    uint32_t chunk_off; /* offset inside chunk */
    uint32_t addr;      /* resolved 16-bit address */
} Sym;

typedef struct {
    uint32_t off;       /* byte offset within chunk */
    uint8_t  kind;      /* 0=abs16, 1=lo8, 2=hi8, 3=rel8, 4=rel16, 5=abs32, 6=diff32 */
    int      sym_idx;
    int      sub_sym;   /* for kind==6 (sym - sub_sym + addend) */
    int32_t  addend;
} Reloc;

typedef struct {
    SecKind  sec;
    int      file_id;
    int      sym_idx;   /* primary defining symbol (-1 if anonymous) */
    uint8_t *data;
    uint32_t len;
    uint32_t cap;
    uint32_t align;
    bool     is_bss;
    bool     alive;
    uint32_t addr;
    Reloc   *relocs;
    uint32_t rel_len;
    uint32_t rel_cap;
} Chunk;

typedef struct {
    CpuMode  cpu;
    Sym     *syms;
    uint32_t sym_len;
    uint32_t sym_cap;
    Chunk   *chunks;
    uint32_t chunk_len;
    uint32_t chunk_cap;
    bool     has_err;
} AsmCtx;

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1u;
    char *p = (char *)malloc(n);
    if (!p) abort();
    memcpy(p, s, n);
    return p;
}

static bool is_local_name(const char *name) {
    return name[0] == '.' && (name[1] == 'L' || name[1] == 'l');
}

static int find_sym_in_file(const AsmCtx *a, const char *name, int file_id) {
    if (is_local_name(name)) {
        for (uint32_t i = 0u; i < a->sym_len; ++i) {
            if (a->syms[i].file_id == file_id && strcmp(a->syms[i].name, name) == 0) {
                return (int)i;
            }
        }
        return -1;
    }
    /* First search file-local non-global symbol in this file */
    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (a->syms[i].file_id == file_id && !a->syms[i].is_global &&
            strcmp(a->syms[i].name, name) == 0) {
            return (int)i;
        }
    }
    /* Then global symbol */
    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (a->syms[i].is_global && strcmp(a->syms[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int intern_sym(AsmCtx *a, const char *name, int file_id, bool force_global) {
    bool loc = is_local_name(name);
    if (loc) force_global = false;

    if (force_global) {
        for (uint32_t i = 0u; i < a->sym_len; ++i) {
            if (a->syms[i].is_global && strcmp(a->syms[i].name, name) == 0) return (int)i;
        }
        /* Promote matching file-local symbol in same file if already created */
        for (uint32_t i = 0u; i < a->sym_len; ++i) {
            if (a->syms[i].file_id == file_id && strcmp(a->syms[i].name, name) == 0) {
                a->syms[i].is_global = true;
                a->syms[i].file_id   = -1;
                return (int)i;
            }
        }
    } else {
        int ex = find_sym_in_file(a, name, file_id);
        if (ex >= 0) return ex;
    }

    if (a->sym_len == a->sym_cap) {
        uint32_t nc = a->sym_cap ? a->sym_cap * 2u : 256u;
        Sym *ns = (Sym *)realloc(a->syms, (size_t)nc * sizeof(Sym));
        if (!ns) abort();
        a->syms    = ns;
        a->sym_cap = nc;
    }
    int idx = (int)a->sym_len++;
    memset(&a->syms[idx], 0, sizeof(Sym));
    a->syms[idx].name      = xstrdup(name);
    a->syms[idx].file_id   = force_global ? -1 : file_id;
    a->syms[idx].is_global = force_global;
    a->syms[idx].chunk_id  = -1;
    return idx;
}

static int new_chunk(AsmCtx *a, SecKind sec, int file_id, int sym_idx) {
    if (a->chunk_len == a->chunk_cap) {
        uint32_t nc = a->chunk_cap ? a->chunk_cap * 2u : 128u;
        Chunk *ncp = (Chunk *)realloc(a->chunks, (size_t)nc * sizeof(Chunk));
        if (!ncp) abort();
        a->chunks    = ncp;
        a->chunk_cap = nc;
    }
    int cid = (int)a->chunk_len++;
    memset(&a->chunks[cid], 0, sizeof(Chunk));
    a->chunks[cid].sec     = sec;
    a->chunks[cid].file_id = file_id;
    a->chunks[cid].sym_idx = sym_idx;
    a->chunks[cid].align   = 1u;
    a->chunks[cid].is_bss  = (sec == SEC_BSS);
    return cid;
}

static void chunk_u8(Chunk *ch, uint8_t b) {
    if (ch->is_bss) { ch->len++; return; }
    if (ch->len == ch->cap) {
        uint32_t nc = ch->cap ? ch->cap * 2u : 64u;
        uint8_t *nd = (uint8_t *)realloc(ch->data, nc);
        if (!nd) abort();
        ch->data = nd;
        ch->cap  = nc;
    }
    ch->data[ch->len++] = b;
}

static void chunk_u16(Chunk *ch, uint16_t v) {
    chunk_u8(ch, (uint8_t)(v & 0xFFu));
    chunk_u8(ch, (uint8_t)((v >> 8u) & 0xFFu));
}

static void chunk_reloc_sub(Chunk *ch, uint32_t off, uint8_t kind, int sym_idx, int sub_sym, int32_t addend) {
    if (ch->rel_len == ch->rel_cap) {
        uint32_t nc = ch->rel_cap ? ch->rel_cap * 2u : 16u;
        Reloc *nr = (Reloc *)realloc(ch->relocs, (size_t)nc * sizeof(Reloc));
        if (!nr) abort();
        ch->relocs  = nr;
        ch->rel_cap = nc;
    }
    ch->relocs[ch->rel_len].off     = off;
    ch->relocs[ch->rel_len].kind    = kind;
    ch->relocs[ch->rel_len].sym_idx = sym_idx;
    ch->relocs[ch->rel_len].sub_sym = sub_sym;
    ch->relocs[ch->rel_len].addend  = addend;
    ch->rel_len++;
}

static void chunk_reloc(Chunk *ch, uint32_t off, uint8_t kind, int sym_idx, int32_t addend) {
    chunk_reloc_sub(ch, off, kind, sym_idx, -1, addend);
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static bool parse_num(const char *s, int64_t *out) {
    s = skip_ws(s);
    bool neg = false;
    if (*s == '-') { neg = true; s++; }
    else if (*s == '+') { s++; }
    uint64_t v = 0u;
    if (*s == '$') {
        s++;
        if (!isxdigit((unsigned char)*s)) return false;
        while (isxdigit((unsigned char)*s)) {
            unsigned d = isdigit((unsigned char)*s) ? (unsigned)(*s - '0')
                       : (unsigned)(tolower((unsigned char)*s) - 'a' + 10);
            v = (v << 4u) | d;
            s++;
        }
    } else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!isxdigit((unsigned char)*s)) return false;
        while (isxdigit((unsigned char)*s)) {
            unsigned d = isdigit((unsigned char)*s) ? (unsigned)(*s - '0')
                       : (unsigned)(tolower((unsigned char)*s) - 'a' + 10);
            v = (v << 4u) | d;
            s++;
        }
    } else if (isdigit((unsigned char)*s)) {
        while (isdigit((unsigned char)*s)) {
            v = v * 10u + (unsigned)(*s - '0');
            s++;
        }
    } else {
        return false;
    }
    s = skip_ws(s);
    if (*s != '\0') return false;
    *out = neg ? -(int64_t)v : (int64_t)v;
    return true;
}

/* Parse expression: [sym] [+/- num] or num */
static bool parse_expr(AsmCtx *a, int file_id, const char *s, int *out_sym, int64_t *out_val) {
    s = skip_ws(s);
    int64_t nv = 0;
    if (parse_num(s, &nv)) {
        *out_sym = -1;
        *out_val = nv;
        return true;
    }
    /* Parse symbol name possibly followed by +/- offset */
    char symbuf[256];
    size_t k = 0u;
    while (*s && *s != '+' && *s != '-' && *s != ' ' && *s != '\t' &&
           *s != '\r' && *s != '\n' && *s != ',' && *s != ')') {
        if (k + 1u < sizeof(symbuf)) symbuf[k++] = *s;
        s++;
    }
    symbuf[k] = '\0';
    if (k == 0u) return false;
    int64_t add = 0;
    s = skip_ws(s);
    if (*s == '+' || *s == '-') {
        int sign = (*s == '-') ? -1 : 1;
        s = skip_ws(s + 1);
        int64_t off = 0;
        if (!parse_num(s, &off)) return false;
        add = sign * off;
    } else if (*s != '\0') {
        return false;
    }
    *out_sym = intern_sym(a, symbuf, file_id, false);
    *out_val = add;
    return true;
}

/* Encode one 6502 / 65C02 / 65816 instruction into chunk ch. */
static bool encode_inst(AsmCtx *a, int file_id, Chunk *ch, const char *mn_in,
                        const char *op_in, bool *m_8bit, bool *x_8bit,
                        const char *fname, uint32_t lineno) {
    char mn[16];
    size_t ml = strlen(mn_in);
    if (ml >= sizeof(mn)) return false;
    for (size_t i = 0u; i <= ml; ++i) mn[i] = (char)toupper((unsigned char)mn_in[i]);

    char op[256];
    const char *p = skip_ws(op_in);
    size_t ol = strlen(p);
    while (ol > 0u && (p[ol - 1u] == ' ' || p[ol - 1u] == '\t' || p[ol - 1u] == '\r' || p[ol - 1u] == '\n')) ol--;
    if (ol >= sizeof(op)) ol = sizeof(op) - 1u;
    memcpy(op, p, ol);
    op[ol] = '\0';

    /* Classify addressing mode */
    AddrMode am = AM_IMP;
    int sym_idx = -1;
    int64_t val = 0;

    if (ol == 0u) {
        am = AM_IMP;
    } else if (ol == 1u && (op[0] == 'A' || op[0] == 'a')) {
        am = AM_ACC;
    } else if (op[0] == '#') {
        const char *q = op + 1;
        if (*q == '<') { am = AM_IMM_LO; q++; }
        else if (*q == '>') { am = AM_IMM_HI; q++; }
        else { am = AM_IMM; }
        if (!parse_expr(a, file_id, q, &sym_idx, &val)) {
            fprintf(stderr, "%s:%u: bad immediate '%s'\n", fname, lineno, op);
            return false;
        }
    } else if (op[0] == '(') {
        char *rp = strchr(op, ')');
        if (!rp) { fprintf(stderr, "%s:%u: missing ')' in '%s'\n", fname, lineno, op); return false; }
        char inner[256];
        size_t il = (size_t)(rp - (op + 1));
        memcpy(inner, op + 1, il);
        inner[il] = '\0';
        const char *after = skip_ws(rp + 1);
        if (after[0] == ',' && (after[1] == 'Y' || after[1] == 'y') && after[2] == '\0') {
            am = AM_INDY;
            if (!parse_expr(a, file_id, inner, &sym_idx, &val)) return false;
        } else if (after[0] == '\0') {
            /* Check if inner ends with ,X */
            char *cm = strchr(inner, ',');
            if (cm && (cm[1] == 'X' || cm[1] == 'x') && cm[2] == '\0') {
                *cm = '\0';
                am = AM_INDX_ABS;
                if (!parse_expr(a, file_id, inner, &sym_idx, &val)) return false;
            } else {
                if (!parse_expr(a, file_id, inner, &sym_idx, &val)) return false;
                if (strcmp(mn, "JMP") == 0) am = AM_IND;
                else am = AM_INDZP;
            }
        } else {
            fprintf(stderr, "%s:%u: bad indirect operand '%s'\n", fname, lineno, op);
            return false;
        }
    } else {
        /* Check branch mnemonics first */
        bool is_rel8 = (strcmp(mn, "BPL") == 0 || strcmp(mn, "BMI") == 0 ||
                        strcmp(mn, "BVC") == 0 || strcmp(mn, "BVS") == 0 ||
                        strcmp(mn, "BCC") == 0 || strcmp(mn, "BCS") == 0 ||
                        strcmp(mn, "BNE") == 0 || strcmp(mn, "BEQ") == 0 ||
                        strcmp(mn, "BRA") == 0);
        if (is_rel8) {
            am = AM_REL8;
            if (!parse_expr(a, file_id, op, &sym_idx, &val)) return false;
        } else if (strcmp(mn, "BRL") == 0) {
            am = AM_REL16;
            if (!parse_expr(a, file_id, op, &sym_idx, &val)) return false;
        } else {
            char *cm = strchr(op, ',');
            if (cm) {
                char idx_c = (char)toupper((unsigned char)*skip_ws(cm + 1));
                *cm = '\0';
                if (!parse_expr(a, file_id, op, &sym_idx, &val)) return false;
                if (idx_c == 'X') {
                    am = (sym_idx < 0 && val >= 0 && val <= 0xFF) ? AM_ZPX : AM_ABSX;
                } else if (idx_c == 'Y') {
                    am = AM_ABSY;
                } else {
                    return false;
                }
            } else {
                if (!parse_expr(a, file_id, op, &sym_idx, &val)) return false;
                if (sym_idx < 0 && val >= 0 && val <= 0xFF &&
                    strcmp(mn, "JMP") != 0 && strcmp(mn, "JSR") != 0) {
                    am = AM_ZP;
                } else {
                    am = AM_ABS;
                }
            }
        }
    }

    /* Implied instructions */
    if (am == AM_IMP) {
        if (strcmp(mn, "BRK") == 0) { chunk_u8(ch, 0x00u); return true; }
        if (strcmp(mn, "PHP") == 0) { chunk_u8(ch, 0x08u); return true; }
        if (strcmp(mn, "CLC") == 0) { chunk_u8(ch, 0x18u); return true; }
        if (strcmp(mn, "PLP") == 0) { chunk_u8(ch, 0x28u); return true; }
        if (strcmp(mn, "SEC") == 0) { chunk_u8(ch, 0x38u); return true; }
        if (strcmp(mn, "RTI") == 0) { chunk_u8(ch, 0x40u); return true; }
        if (strcmp(mn, "PHA") == 0) { chunk_u8(ch, 0x48u); return true; }
        if (strcmp(mn, "CLI") == 0) { chunk_u8(ch, 0x58u); return true; }
        if (strcmp(mn, "RTS") == 0) { chunk_u8(ch, 0x60u); return true; }
        if (strcmp(mn, "PLA") == 0) { chunk_u8(ch, 0x68u); return true; }
        if (strcmp(mn, "SEI") == 0) { chunk_u8(ch, 0x78u); return true; }
        if (strcmp(mn, "DEY") == 0) { chunk_u8(ch, 0x88u); return true; }
        if (strcmp(mn, "TXA") == 0) { chunk_u8(ch, 0x8Au); return true; }
        if (strcmp(mn, "TYA") == 0) { chunk_u8(ch, 0x98u); return true; }
        if (strcmp(mn, "TXS") == 0) { chunk_u8(ch, 0x9Au); return true; }
        if (strcmp(mn, "TAY") == 0) { chunk_u8(ch, 0xA8u); return true; }
        if (strcmp(mn, "TAX") == 0) { chunk_u8(ch, 0xAAu); return true; }
        if (strcmp(mn, "CLV") == 0) { chunk_u8(ch, 0xB8u); return true; }
        if (strcmp(mn, "TSX") == 0) { chunk_u8(ch, 0xBAu); return true; }
        if (strcmp(mn, "INY") == 0) { chunk_u8(ch, 0xC8u); return true; }
        if (strcmp(mn, "DEX") == 0) { chunk_u8(ch, 0xCAu); return true; }
        if (strcmp(mn, "CLD") == 0) { chunk_u8(ch, 0xD8u); return true; }
        if (strcmp(mn, "INX") == 0) { chunk_u8(ch, 0xE8u); return true; }
        if (strcmp(mn, "NOP") == 0) { chunk_u8(ch, 0xEAu); return true; }
        if (strcmp(mn, "SED") == 0) { chunk_u8(ch, 0xF8u); return true; }
        /* 65C02+ implied */
        if (strcmp(mn, "PHX") == 0 || strcmp(mn, "PLX") == 0 ||
            strcmp(mn, "PHY") == 0 || strcmp(mn, "PLY") == 0) {
            if (a->cpu == CPU_6502) {
                fprintf(stderr, "%s:%u: %s illegal on NMOS 6502\n", fname, lineno, mn);
                return false;
            }
            chunk_u8(ch, strcmp(mn, "PHX") == 0 ? 0xDAu :
                         strcmp(mn, "PLX") == 0 ? 0xFAu :
                         strcmp(mn, "PHY") == 0 ? 0x5Au : 0x7Au);
            return true;
        }
        /* 65816-only implied */
        if (strcmp(mn, "XCE") == 0 || strcmp(mn, "XBA") == 0 ||
            strcmp(mn, "TCS") == 0 || strcmp(mn, "TSC") == 0 ||
            strcmp(mn, "TCD") == 0 || strcmp(mn, "TDC") == 0) {
            if (a->cpu != CPU_65816) {
                fprintf(stderr, "%s:%u: %s requires 65816\n", fname, lineno, mn);
                return false;
            }
            chunk_u8(ch, strcmp(mn, "XCE") == 0 ? 0xFBu :
                         strcmp(mn, "XBA") == 0 ? 0xEBu :
                         strcmp(mn, "TCS") == 0 ? 0x1Bu :
                         strcmp(mn, "TSC") == 0 ? 0x3Bu :
                         strcmp(mn, "TCD") == 0 ? 0x5Bu : 0x7Bu);
            return true;
        }
        fprintf(stderr, "%s:%u: unknown implied mnemonic '%s'\n", fname, lineno, mn);
        return false;
    }

    /* Accumulator shifts / inc / dec */
    if (am == AM_ACC) {
        if (strcmp(mn, "ASL") == 0) { chunk_u8(ch, 0x0Au); return true; }
        if (strcmp(mn, "ROL") == 0) { chunk_u8(ch, 0x2Au); return true; }
        if (strcmp(mn, "LSR") == 0) { chunk_u8(ch, 0x4Au); return true; }
        if (strcmp(mn, "ROR") == 0) { chunk_u8(ch, 0x6Au); return true; }
        if (strcmp(mn, "INC") == 0 || strcmp(mn, "DEC") == 0) {
            if (a->cpu == CPU_6502) {
                fprintf(stderr, "%s:%u: %s A illegal on NMOS 6502\n", fname, lineno, mn);
                return false;
            }
            chunk_u8(ch, strcmp(mn, "INC") == 0 ? 0x1Au : 0x3Au);
            return true;
        }
        return false;
    }

    /* 65816 SEP / REP */
    if (strcmp(mn, "SEP") == 0 || strcmp(mn, "REP") == 0) {
        if (a->cpu != CPU_65816 || am != AM_IMM || sym_idx >= 0) {
            fprintf(stderr, "%s:%u: %s requires 65816 immediate\n", fname, lineno, mn);
            return false;
        }
        uint8_t mask = (uint8_t)(val & 0xFF);
        chunk_u8(ch, strcmp(mn, "SEP") == 0 ? 0xE2u : 0xC2u);
        chunk_u8(ch, mask);
        if (strcmp(mn, "SEP") == 0) {
            if (mask & 0x20u) *m_8bit = true;
            if (mask & 0x10u) *x_8bit = true;
        } else {
            if (mask & 0x20u) *m_8bit = false;
            if (mask & 0x10u) *x_8bit = false;
        }
        return true;
    }

    /* Relative branches */
    if (am == AM_REL8) {
        uint8_t opc = 0u;
        if      (strcmp(mn, "BPL") == 0) opc = 0x10u;
        else if (strcmp(mn, "BMI") == 0) opc = 0x30u;
        else if (strcmp(mn, "BVC") == 0) opc = 0x50u;
        else if (strcmp(mn, "BVS") == 0) opc = 0x70u;
        else if (strcmp(mn, "BCC") == 0) opc = 0x90u;
        else if (strcmp(mn, "BCS") == 0) opc = 0xB0u;
        else if (strcmp(mn, "BNE") == 0) opc = 0xD0u;
        else if (strcmp(mn, "BEQ") == 0) opc = 0xF0u;
        else if (strcmp(mn, "BRA") == 0) {
            if (a->cpu == CPU_6502) {
                fprintf(stderr, "%s:%u: BRA illegal on NMOS 6502\n", fname, lineno);
                return false;
            }
            opc = 0x80u;
        }
        chunk_u8(ch, opc);
        uint32_t pos = ch->len;
        chunk_u8(ch, 0u);
        if (sym_idx >= 0) chunk_reloc(ch, pos, 3u, sym_idx, (int32_t)val);
        else ch->data[pos] = (uint8_t)(val & 0xFF);
        return true;
    }

    if (am == AM_REL16) {
        if (a->cpu != CPU_65816) {
            fprintf(stderr, "%s:%u: BRL requires 65816\n", fname, lineno);
            return false;
        }
        chunk_u8(ch, 0x82u);
        uint32_t pos = ch->len;
        chunk_u16(ch, 0u);
        if (sym_idx >= 0) chunk_reloc(ch, pos, 4u, sym_idx, (int32_t)val);
        return true;
    }

    /* Jumps & Calls */
    if (strcmp(mn, "JMP") == 0) {
        if (am == AM_ABS) {
            chunk_u8(ch, 0x4Cu);
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        if (am == AM_IND) {
            chunk_u8(ch, 0x6Cu);
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        if (am == AM_INDX_ABS) {
            if (a->cpu == CPU_6502) {
                fprintf(stderr, "%s:%u: JMP (abs,X) illegal on NMOS 6502\n", fname, lineno);
                return false;
            }
            chunk_u8(ch, 0x7Cu);
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        return false;
    }

    if (strcmp(mn, "JSR") == 0) {
        if (am == AM_ABS) {
            chunk_u8(ch, 0x20u);
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        if (am == AM_INDX_ABS) {
            if (a->cpu != CPU_65816) {
                fprintf(stderr, "%s:%u: JSR (abs,X) requires 65816\n", fname, lineno);
                return false;
            }
            chunk_u8(ch, 0xFCu);
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        return false;
    }

    /* Group 1 ALU + LDA/STA: ORA, AND, EOR, ADC, STA, LDA, CMP, SBC */
    int g1 = -1;
    if      (strcmp(mn, "ORA") == 0) g1 = 0;
    else if (strcmp(mn, "AND") == 0) g1 = 1;
    else if (strcmp(mn, "EOR") == 0) g1 = 2;
    else if (strcmp(mn, "ADC") == 0) g1 = 3;
    else if (strcmp(mn, "STA") == 0) g1 = 4;
    else if (strcmp(mn, "LDA") == 0) g1 = 5;
    else if (strcmp(mn, "CMP") == 0) g1 = 6;
    else if (strcmp(mn, "SBC") == 0) g1 = 7;

    if (g1 >= 0) {
        uint8_t base = (uint8_t)(g1 << 5u);
        if (am == AM_IMM || am == AM_IMM_LO || am == AM_IMM_HI) {
            if (g1 == 4) return false; /* no STA #imm */
            chunk_u8(ch, (uint8_t)(base | 0x09u));
            bool is16 = (a->cpu == CPU_65816 && !(*m_8bit) && am == AM_IMM);
            uint32_t pos = ch->len;
            if (is16) {
                chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
                if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            } else {
                uint8_t bv = (am == AM_IMM_HI) ? (uint8_t)((val >> 8) & 0xFF) : (uint8_t)(val & 0xFF);
                chunk_u8(ch, sym_idx >= 0 ? 0u : bv);
                if (sym_idx >= 0) chunk_reloc(ch, pos, (am == AM_IMM_HI) ? 2u : 1u, sym_idx, (int32_t)val);
            }
            return true;
        }
        if (am == AM_ZP) {
            chunk_u8(ch, (uint8_t)(base | 0x05u));
            chunk_u8(ch, (uint8_t)(val & 0xFF));
            return true;
        }
        if (am == AM_ZPX) {
            chunk_u8(ch, (uint8_t)(base | 0x15u));
            chunk_u8(ch, (uint8_t)(val & 0xFF));
            return true;
        }
        if (am == AM_ABS) {
            chunk_u8(ch, (uint8_t)(base | 0x0Du));
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        if (am == AM_ABSX) {
            chunk_u8(ch, (uint8_t)(base | 0x1Du));
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        if (am == AM_ABSY) {
            chunk_u8(ch, (uint8_t)(base | 0x19u));
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        if (am == AM_INDY) {
            chunk_u8(ch, (uint8_t)(base | 0x11u));
            chunk_u8(ch, (uint8_t)(val & 0xFF));
            return true;
        }
        if (am == AM_INDZP) {
            if (a->cpu == CPU_6502) {
                fprintf(stderr, "%s:%u: %s (zp) illegal on NMOS 6502\n", fname, lineno, mn);
                return false;
            }
            chunk_u8(ch, (uint8_t)(base | 0x12u));
            chunk_u8(ch, (uint8_t)(val & 0xFF));
            return true;
        }
        return false;
    }

    /* STZ (65C02 / 65816) */
    if (strcmp(mn, "STZ") == 0) {
        if (a->cpu == CPU_6502) {
            fprintf(stderr, "%s:%u: STZ illegal on NMOS 6502\n", fname, lineno);
            return false;
        }
        if (am == AM_ZP) { chunk_u8(ch, 0x64u); chunk_u8(ch, (uint8_t)(val & 0xFF)); return true; }
        if (am == AM_ABS) {
            chunk_u8(ch, 0x9Cu);
            uint32_t pos = ch->len;
            chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
            if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            return true;
        }
        return false;
    }

    /* RMW ZP / ABS: ASL, ROL, LSR, ROR, DEC, INC */
    if (am == AM_ZP) {
        if (strcmp(mn, "ASL") == 0) { chunk_u8(ch, 0x06u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "ROL") == 0) { chunk_u8(ch, 0x26u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "LSR") == 0) { chunk_u8(ch, 0x46u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "ROR") == 0) { chunk_u8(ch, 0x66u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "DEC") == 0) { chunk_u8(ch, 0xC6u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "INC") == 0) { chunk_u8(ch, 0xE6u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "STX") == 0) { chunk_u8(ch, 0x86u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "LDX") == 0) { chunk_u8(ch, 0xA6u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "STY") == 0) { chunk_u8(ch, 0x84u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "LDY") == 0) { chunk_u8(ch, 0xA4u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "CPX") == 0) { chunk_u8(ch, 0xE4u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "CPY") == 0) { chunk_u8(ch, 0xC4u); chunk_u8(ch, (uint8_t)val); return true; }
        if (strcmp(mn, "BIT") == 0) { chunk_u8(ch, 0x24u); chunk_u8(ch, (uint8_t)val); return true; }
    }

    /* Index immediate ops: LDX, LDY, CPX, CPY */
    if (am == AM_IMM || am == AM_IMM_LO || am == AM_IMM_HI) {
        uint8_t opc = 0u;
        if      (strcmp(mn, "LDX") == 0) opc = 0xA2u;
        else if (strcmp(mn, "LDY") == 0) opc = 0xA0u;
        else if (strcmp(mn, "CPX") == 0) opc = 0xE0u;
        else if (strcmp(mn, "CPY") == 0) opc = 0xC0u;
        if (opc != 0u) {
            chunk_u8(ch, opc);
            bool is16 = (a->cpu == CPU_65816 && !(*x_8bit) && am == AM_IMM);
            uint32_t pos = ch->len;
            if (is16) {
                chunk_u16(ch, sym_idx >= 0 ? 0u : (uint16_t)val);
                if (sym_idx >= 0) chunk_reloc(ch, pos, 0u, sym_idx, (int32_t)val);
            } else {
                uint8_t bv = (am == AM_IMM_HI) ? (uint8_t)((val >> 8) & 0xFF) : (uint8_t)(val & 0xFF);
                chunk_u8(ch, sym_idx >= 0 ? 0u : bv);
                if (sym_idx >= 0) chunk_reloc(ch, pos, (am == AM_IMM_HI) ? 2u : 1u, sym_idx, (int32_t)val);
            }
            return true;
        }
    }

    fprintf(stderr, "%s:%u: unsupported instruction '%s %s' (mode %d)\n", fname, lineno, mn, op, (int)am);
    return false;
}

static bool assemble_file(AsmCtx *a, const char *path, int file_id) {
    FILE *fp = fopen(path, "r");
    if (!fp) { fprintf(stderr, "mos65_as_sim: cannot open '%s'\n", path); return false; }

    SecKind cur_sec = SEC_TEXT;
    int cur_chunk = -1;
    uint32_t pending_align = 1u;
    bool m_8bit = (a->cpu != CPU_65816);
    bool x_8bit = (a->cpu != CPU_65816);

    /* Track symbols declared .globl or .weak in this file before definition */
    char line[4096];
    uint32_t lineno = 0u;
    while (fgets(line, (int)sizeof(line), fp)) {
        lineno++;
        /* Strip comments (';' outside double quotes) */
        bool in_q = false, esc = false;
        for (char *q = line; *q; ++q) {
            if (esc) { esc = false; continue; }
            if (*q == '\\' && in_q) { esc = true; continue; }
            if (*q == '"') { in_q = !in_q; continue; }
            if (!in_q && *q == ';') { *q = '\0'; break; }
        }
        char *p = (char *)skip_ws(line);
        if (*p == '\0') continue;

        /* Label definition? */
        if (!in_q) {
            char *col = NULL;
            for (char *q = p; *q && *q != ' ' && *q != '\t' && *q != '"'; ++q) {
                if (*q == ':') { col = q; break; }
            }
            if (col) {
                *col = '\0';
                char *lbl = p;
                p = (char *)skip_ws(col + 1);
                bool loc = is_local_name(lbl);
                int si = intern_sym(a, lbl, file_id, false);
                if (!loc) {
                    int cid = new_chunk(a, cur_sec, file_id, si);
                    a->chunks[cid].align = pending_align;
                    pending_align = 1u;
                    if (!a->syms[si].defined || a->syms[si].is_weak) {
                        bool was_weak = a->syms[si].is_weak && a->syms[si].defined;
                        a->syms[si].defined   = true;
                        a->syms[si].chunk_id  = cid;
                        a->syms[si].chunk_off = 0u;
                        if (was_weak) a->syms[si].is_weak = false;
                    }
                    cur_chunk = cid;
                    if (a->cpu == CPU_65816) {
                        if (strcmp(lbl, "_start") == 0) { m_8bit = true; x_8bit = true; }
                        else { m_8bit = false; x_8bit = false; }
                    }
                } else {
                    if (cur_chunk < 0) cur_chunk = new_chunk(a, cur_sec, file_id, -1);
                    a->syms[si].defined   = true;
                    a->syms[si].chunk_id  = cur_chunk;
                    a->syms[si].chunk_off = a->chunks[cur_chunk].len;
                    if (a->cpu == CPU_65816 && strncmp(lbl, ".LF", 3u) == 0) {
                        m_8bit = false;
                        x_8bit = false;
                    }
                }
                if (*p == '\0') continue;
            }
        }

        /* Directives */
        if (*p == '.') {
            char dir[64];
            size_t dl = 0u;
            while (*p && !isspace((unsigned char)*p) && dl + 1u < sizeof(dir)) dir[dl++] = *p++;
            dir[dl] = '\0';
            p = (char *)skip_ws(p);

            if (strcmp(dir, ".text") == 0) { cur_sec = SEC_TEXT; cur_chunk = -1; continue; }
            if (strcmp(dir, ".rodata") == 0) { cur_sec = SEC_RODATA; cur_chunk = -1; continue; }
            if (strcmp(dir, ".data") == 0) { cur_sec = SEC_DATA; cur_chunk = -1; continue; }
            if (strcmp(dir, ".bss") == 0) { cur_sec = SEC_BSS; cur_chunk = -1; continue; }
            if (strcmp(dir, ".section") == 0) {
                if (strncmp(p, ".rodata", 7u) == 0 || strstr(p, "rodata")) cur_sec = SEC_RODATA;
                else if (strncmp(p, ".bss", 4u) == 0 || strncmp(p, ".tbss", 5u) == 0 || strstr(p, "nobits")) cur_sec = SEC_BSS;
                else if (strncmp(p, ".text", 5u) == 0) cur_sec = SEC_TEXT;
                else cur_sec = SEC_DATA;
                cur_chunk = -1;
                continue;
            }
            if (strcmp(dir, ".globl") == 0 || strcmp(dir, ".global") == 0) {
                char *end = p;
                while (*end && !isspace((unsigned char)*end)) end++;
                *end = '\0';
                (void)intern_sym(a, p, file_id, true);
                continue;
            }
            if (strcmp(dir, ".weak") == 0) {
                char *end = p;
                while (*end && !isspace((unsigned char)*end)) end++;
                *end = '\0';
                int si = intern_sym(a, p, file_id, true);
                if (!a->syms[si].defined) a->syms[si].is_weak = true;
                continue;
            }
            if (strcmp(dir, ".set") == 0 || strcmp(dir, ".equ") == 0) {
                char *cm = strchr(p, ',');
                if (cm) {
                    *cm = '\0';
                    char *lhs = p;
                    char *le = lhs;
                    while (*le && !isspace((unsigned char)*le)) le++;
                    *le = '\0';
                    char *rhs = (char *)skip_ws(cm + 1);
                    char *re = rhs;
                    while (*re && !isspace((unsigned char)*re)) re++;
                    *re = '\0';
                    int dst_si = intern_sym(a, lhs, file_id, false);
                    int src_si = intern_sym(a, rhs, file_id, false);
                    if (a->syms[src_si].defined) {
                        a->syms[dst_si].defined   = true;
                        a->syms[dst_si].chunk_id  = a->syms[src_si].chunk_id;
                        a->syms[dst_si].chunk_off = a->syms[src_si].chunk_off;
                    }
                }
                continue;
            }
            if (strcmp(dir, ".type") == 0 || strcmp(dir, ".size") == 0 ||
                strcmp(dir, ".file") == 0 || strcmp(dir, ".loc") == 0 ||
                strcmp(dir, ".ident") == 0 || strcmp(dir, ".hidden") == 0 ||
                strcmp(dir, ".local") == 0) {
                continue;
            }
            if (strcmp(dir, ".p2align") == 0 || strcmp(dir, ".balign") == 0 || strcmp(dir, ".align") == 0) {
                int64_t av = 0;
                char *cm = strchr(p, ',');
                if (cm) *cm = '\0';
                if (parse_num(p, &av) && av >= 0 && av <= 16) {
                    uint32_t al = (strcmp(dir, ".p2align") == 0) ? (1u << (uint32_t)av) : (uint32_t)(av > 0 ? av : 1);
                    if (cur_chunk < 0) {
                        pending_align = al;
                    } else {
                        Chunk *ch = &a->chunks[cur_chunk];
                        if (al > ch->align) ch->align = al;
                        while (ch->len % al != 0u) chunk_u8(ch, 0u);
                    }
                }
                continue;
            }
            if (strcmp(dir, ".zero") == 0 || strcmp(dir, ".space") == 0 || strcmp(dir, ".skip") == 0) {
                int64_t n = 0;
                if (!parse_num(p, &n) || n < 0) { fclose(fp); return false; }
                if (cur_chunk < 0) cur_chunk = new_chunk(a, cur_sec, file_id, -1);
                for (int64_t i = 0; i < n; ++i) chunk_u8(&a->chunks[cur_chunk], 0u);
                continue;
            }
            if (strcmp(dir, ".asciz") == 0 || strcmp(dir, ".string") == 0 || strcmp(dir, ".ascii") == 0) {
                if (cur_chunk < 0) cur_chunk = new_chunk(a, cur_sec, file_id, -1);
                char *q = strchr(p, '"');
                if (!q) { fclose(fp); return false; }
                q++;
                while (*q && *q != '"') {
                    uint8_t chv = (uint8_t)*q++;
                    if (chv == '\\' && *q) {
                        char e = *q++;
                        if      (e == 'n') chv = '\n';
                        else if (e == 'r') chv = '\r';
                        else if (e == 't') chv = '\t';
                        else if (e == '\\') chv = '\\';
                        else if (e == '"') chv = '"';
                        else if (e == '0' || (e >= '0' && e <= '7')) {
                            unsigned ov = (unsigned)(e - '0');
                            for (int d = 0; d < 2 && *q >= '0' && *q <= '7'; ++d) {
                                ov = ov * 8u + (unsigned)(*q++ - '0');
                            }
                            chv = (uint8_t)ov;
                        } else if (e == 'x') {
                            unsigned xv = 0u;
                            while (isxdigit((unsigned char)*q)) {
                                unsigned d = isdigit((unsigned char)*q) ? (unsigned)(*q - '0')
                                           : (unsigned)(tolower((unsigned char)*q) - 'a' + 10);
                                xv = (xv << 4u) | d;
                                q++;
                            }
                            chv = (uint8_t)xv;
                        } else {
                            chv = (uint8_t)e;
                        }
                    }
                    chunk_u8(&a->chunks[cur_chunk], chv);
                }
                if (strcmp(dir, ".ascii") != 0) chunk_u8(&a->chunks[cur_chunk], 0u);
                continue;
            }
            if (strcmp(dir, ".byte") == 0 || strcmp(dir, ".short") == 0 || strcmp(dir, ".word") == 0 ||
                strcmp(dir, ".2byte") == 0 || strcmp(dir, ".long") == 0 || strcmp(dir, ".4byte") == 0 ||
                strcmp(dir, ".quad") == 0) {
                if (cur_chunk < 0) cur_chunk = new_chunk(a, cur_sec, file_id, -1);
                Chunk *ch = &a->chunks[cur_chunk];
                int sz = (strcmp(dir, ".byte") == 0) ? 1
                       : (strcmp(dir, ".long") == 0 || strcmp(dir, ".4byte") == 0) ? 4
                       : (strcmp(dir, ".quad") == 0) ? 8 : 2;
                char *tok = p;
                while (*tok) {
                    char *cm = strchr(tok, ',');
                    if (cm) *cm = '\0';
                    int si = -1, sub_si = -1;
                    int64_t ev = 0;
                    if (!parse_expr(a, file_id, tok, &si, &ev)) {
                        /* Check for symA - symB [+/- num] */
                        char *minus = strchr(tok, '-');
                        bool ok_diff = false;
                        if (minus && minus > tok && sz == 4) {
                            *minus = '\0';
                            int s1 = -1, s2 = -1;
                            int64_t v1 = 0, v2 = 0;
                            if (parse_expr(a, file_id, tok, &s1, &v1) && s1 >= 0 &&
                                parse_expr(a, file_id, minus + 1, &s2, &v2) && s2 >= 0) {
                                si = s1; sub_si = s2; ev = v1 - v2; ok_diff = true;
                            }
                            *minus = '-';
                        }
                        if (!ok_diff) {
                            fprintf(stderr, "%s:%u: bad data item '%s'\n", path, lineno, tok);
                            fclose(fp);
                            return false;
                        }
                    }
                    if (sz == 1) {
                        uint32_t pos = ch->len;
                        chunk_u8(ch, si >= 0 ? 0u : (uint8_t)(ev & 0xFF));
                        if (si >= 0) chunk_reloc(ch, pos, 1u, si, (int32_t)ev);
                    } else if (sz == 2) {
                        uint32_t pos = ch->len;
                        chunk_u16(ch, si >= 0 ? 0u : (uint16_t)(ev & 0xFFFF));
                        if (si >= 0) chunk_reloc(ch, pos, 0u, si, (int32_t)ev);
                    } else if (sz == 4) {
                        uint32_t pos = ch->len;
                        uint32_t u32 = si >= 0 ? 0u : (uint32_t)ev;
                        chunk_u16(ch, (uint16_t)(u32 & 0xFFFFu));
                        chunk_u16(ch, (uint16_t)((u32 >> 16u) & 0xFFFFu));
                        if (sub_si >= 0) chunk_reloc_sub(ch, pos, 6u, si, sub_si, (int32_t)ev);
                        else if (si >= 0) chunk_reloc(ch, pos, 5u, si, (int32_t)ev);
                    } else {
                        uint64_t u64 = (uint64_t)ev;
                        for (int b = 0; b < 8; ++b) chunk_u8(ch, (uint8_t)((u64 >> (b * 8)) & 0xFFu));
                    }
                    if (!cm) break;
                    tok = (char *)skip_ws(cm + 1);
                }
                continue;
            }
            if (strcmp(dir, ".set") == 0 || strcmp(dir, ".equ") == 0) {
                continue;
            }
            fprintf(stderr, "%s:%u: unsupported directive '%s'\n", path, lineno, dir);
            fclose(fp);
            return false;
        }

        /* Instruction line */
        char mn[32];
        size_t ml = 0u;
        while (*p && !isspace((unsigned char)*p) && ml + 1u < sizeof(mn)) mn[ml++] = *p++;
        mn[ml] = '\0';
        p = (char *)skip_ws(p);
        if (cur_chunk < 0) cur_chunk = new_chunk(a, cur_sec, file_id, -1);
        if (!encode_inst(a, file_id, &a->chunks[cur_chunk], mn, p, &m_8bit, &x_8bit, path, lineno)) {
            fclose(fp);
            return false;
        }
    }

    fclose(fp);
    return true;
}

static bool link_and_load(AsmCtx *a, uint8_t mem[65536], uint16_t *entry_pc) {
    int start_sym = -1;
    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (a->syms[i].is_global && strcmp(a->syms[i].name, "_start") == 0 && a->syms[i].defined) {
            start_sym = (int)i;
            break;
        }
    }
    if (start_sym < 0) {
        fprintf(stderr, "mos65_as_sim: undefined _start\n");
        return false;
    }

    /* Resolve any undefined non-global refs to matching globals */
    for (uint32_t ci = 0u; ci < a->chunk_len; ++ci) {
        Chunk *ch = &a->chunks[ci];
        for (uint32_t ri = 0u; ri < ch->rel_len; ++ri) {
            int si = ch->relocs[ri].sym_idx;
            if (!a->syms[si].defined) {
                for (uint32_t g = 0u; g < a->sym_len; ++g) {
                    if (a->syms[g].is_global && a->syms[g].defined &&
                        strcmp(a->syms[g].name, a->syms[si].name) == 0) {
                        ch->relocs[ri].sym_idx = (int)g;
                        break;
                    }
                }
            }
        }
    }

    /* Mark reachable chunks starting from _start */
    int *queue = (int *)malloc(((size_t)a->chunk_len + 1u) * sizeof(int));
    if (!queue) abort();
    uint32_t qh = 0u, qt = 0u;
    int sc = a->syms[start_sym].chunk_id;
    a->chunks[sc].alive = true;
    queue[qt++] = sc;

    while (qh < qt) {
        int cid = queue[qh++];
        const Chunk *ch = &a->chunks[cid];
        for (uint32_t ri = 0u; ri < ch->rel_len; ++ri) {
            int si = ch->relocs[ri].sym_idx;
            if (!a->syms[si].defined) {
                fprintf(stderr, "mos65_as_sim: undefined symbol '%s'\n", a->syms[si].name);
                free(queue);
                return false;
            }
            int tc = a->syms[si].chunk_id;
            if (tc >= 0 && !a->chunks[tc].alive) {
                a->chunks[tc].alive = true;
                queue[qt++] = tc;
            }
            if (ch->relocs[ri].kind == 6u && ch->relocs[ri].sub_sym >= 0) {
                int s2 = ch->relocs[ri].sub_sym;
                if (a->syms[s2].defined) {
                    int tc2 = a->syms[s2].chunk_id;
                    if (tc2 >= 0 && !a->chunks[tc2].alive) {
                        a->chunks[tc2].alive = true;
                        queue[qt++] = tc2;
                    }
                }
            }
        }
    }
    free(queue);

    /* Assign addresses starting at $0400: TEXT -> RODATA -> DATA -> BSS */
    uint32_t cur = 0x0400u;
    for (int sk = 0; sk < 4; ++sk) {
        for (uint32_t ci = 0u; ci < a->chunk_len; ++ci) {
            Chunk *ch = &a->chunks[ci];
            if (!ch->alive || (int)ch->sec != sk) continue;
            uint32_t al = ch->align > 1u ? ch->align : 1u;
            cur = (cur + al - 1u) & ~(al - 1u);
            ch->addr = cur;
            cur += ch->len;
            if (cur > 0xFB00u) {
                fprintf(stderr, "mos65_as_sim: image exceeds 64 KiB RAM ($%04X > $FB00)\n", cur);
                return false;
            }
        }
    }

    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (a->syms[i].defined && a->syms[i].chunk_id >= 0 && a->chunks[a->syms[i].chunk_id].alive) {
            a->syms[i].addr = a->chunks[a->syms[i].chunk_id].addr + a->syms[i].chunk_off;
        }
    }

    /* Copy bytes into RAM & apply relocations */
    memset(mem, 0, 65536u);
    for (uint32_t ci = 0u; ci < a->chunk_len; ++ci) {
        Chunk *ch = &a->chunks[ci];
        if (!ch->alive) continue;
        if (!ch->is_bss && ch->len > 0u) {
            memcpy(mem + ch->addr, ch->data, ch->len);
        }
        for (uint32_t ri = 0u; ri < ch->rel_len; ++ri) {
            const Reloc *r = &ch->relocs[ri];
            uint32_t S = a->syms[r->sym_idx].addr;
            uint32_t P = ch->addr + r->off;
            int64_t SA = (int64_t)S + (int64_t)r->addend;
            if (r->kind == 0u) {
                mem[P]      = (uint8_t)(SA & 0xFF);
                mem[P + 1u] = (uint8_t)((SA >> 8) & 0xFF);
            } else if (r->kind == 1u) {
                mem[P] = (uint8_t)(SA & 0xFF);
            } else if (r->kind == 2u) {
                mem[P] = (uint8_t)((SA >> 8) & 0xFF);
            } else if (r->kind == 3u) {
                int64_t d = SA - (int64_t)(P + 1u);
                if (d < -128 || d > 127) {
                    fprintf(stderr, "mos65_as_sim: rel8 overflow (%lld) to '%s' at $%04X\n",
                            (long long)d, a->syms[r->sym_idx].name, P);
                    return false;
                }
                mem[P] = (uint8_t)(int8_t)d;
            } else if (r->kind == 4u) {
                int64_t d = SA - (int64_t)(P + 2u);
                if (d < -32768 || d > 32767) {
                    fprintf(stderr, "mos65_as_sim: rel16 overflow (%lld)\n", (long long)d);
                    return false;
                }
                uint16_t u = (uint16_t)(int16_t)d;
                mem[P]      = (uint8_t)(u & 0xFFu);
                mem[P + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
            } else if (r->kind == 5u || r->kind == 6u) {
                int64_t diff = (r->kind == 6u && r->sub_sym >= 0)
                               ? (SA - (int64_t)a->syms[r->sub_sym].addr) : SA;
                uint32_t u = (uint32_t)diff;
                mem[P]      = (uint8_t)(u & 0xFFu);
                mem[P + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
                mem[P + 2u] = (uint8_t)((u >> 16u) & 0xFFu);
                mem[P + 3u] = (uint8_t)((u >> 24u) & 0xFFu);
            }
        }
    }

    *entry_pc = (uint16_t)a->syms[start_sym].addr;
    return true;
}

static uint16_t rd16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

/* Load an ELF32 (EM_MOS = 6502) linked executable directly into 64 KiB RAM. */
static bool load_elf32(const char *path, uint8_t mem[65536], uint16_t *entry_pc) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "mos65_as_sim: cannot open ELF '%s'\n", path); return false; }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 52) { fclose(fp); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) abort();
    if (fread(buf, 1u, (size_t)sz, fp) != (size_t)sz) { free(buf); fclose(fp); return false; }
    fclose(fp);

    if (buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F' ||
        buf[4] != 1u || buf[5] != 1u) {
        fprintf(stderr, "mos65_as_sim: not an ELF32 LE file: '%s'\n", path);
        free(buf);
        return false;
    }
    uint16_t e_machine = rd16_le(buf + 18);
    if (e_machine != 6502u) {
        fprintf(stderr, "mos65_as_sim: expected EM_MOS (6502), got %u\n", (unsigned)e_machine);
        free(buf);
        return false;
    }
    uint32_t e_entry = rd32_le(buf + 24);
    uint32_t e_phoff = rd32_le(buf + 28);
    uint16_t e_phent = rd16_le(buf + 42);
    uint16_t e_phnum = rd16_le(buf + 44);
    memset(mem, 0, 65536u);
    for (uint16_t i = 0u; i < e_phnum; ++i) {
        uint32_t off = e_phoff + (uint32_t)i * e_phent;
        if (off + 32u > (uint32_t)sz) break;
        uint32_t p_type   = rd32_le(buf + off + 0);
        uint32_t p_offset = rd32_le(buf + off + 4);
        uint32_t p_vaddr  = rd32_le(buf + off + 8);
        uint32_t p_filesz = rd32_le(buf + off + 16);
        if (p_type == 1u && p_filesz > 0u) {
            if (p_vaddr + p_filesz > 65536u || p_offset + p_filesz > (uint32_t)sz) {
                fprintf(stderr, "mos65_as_sim: PT_LOAD out of bounds\n");
                free(buf);
                return false;
            }
            memcpy(mem + p_vaddr, buf + p_offset, p_filesz);
        }
    }
    *entry_pc = (uint16_t)e_entry;
    free(buf);
    return true;
}

/* =========================================================================
 * Exact MOS 6502 / WDC 65C02 / WDC 65816 CPU Simulator
 * ========================================================================= */

#define FL_C 0x01u
#define FL_Z 0x02u
#define FL_I 0x04u
#define FL_D 0x08u
#define FL_X 0x10u
#define FL_M 0x20u
#define FL_V 0x40u
#define FL_N 0x80u

typedef struct {
    CpuMode  cpu;
    uint16_t a;   /* 16-bit C accumulator on 65816; low byte A on 6502/65C02 */
    uint16_t x;
    uint16_t y;
    uint16_t sp;  /* $0100..$01FF in emulation/6502/65C02; full 16-bit in 65816 native */
    uint16_t pc;
    uint16_t dp;  /* 65816 Direct Page (0x0000) */
    uint8_t  p;
    bool     emul; /* 65816 emulation flag (true on 6502/65C02 or at 65816 reset) */
    uint8_t  mem[65536];
    bool     halted;
    int      exit_code;
} Cpu;

static inline bool is_m16(const Cpu *c) {
    return c->cpu == CPU_65816 && !c->emul && ((c->p & FL_M) == 0u);
}

static inline bool is_x16(const Cpu *c) {
    return c->cpu == CPU_65816 && !c->emul && ((c->p & FL_X) == 0u);
}

static uint8_t rd8(const Cpu *c, uint16_t addr) {
    return c->mem[addr];
}

static uint16_t rd16(const Cpu *c, uint16_t addr) {
    return (uint16_t)((uint16_t)c->mem[addr] | ((uint16_t)c->mem[(uint16_t)(addr + 1u)] << 8u));
}

static uint16_t rd16_zp(const Cpu *c, uint8_t zp) {
    uint16_t a0 = (uint16_t)(c->dp + zp);
    uint16_t a1 = (c->emul && (c->dp & 0xFFu) == 0u)
                  ? (uint16_t)((c->dp & 0xFF00u) | (uint8_t)(zp + 1u))
                  : (uint16_t)(a0 + 1u);
    return (uint16_t)((uint16_t)c->mem[a0] | ((uint16_t)c->mem[a1] << 8u));
}

static void wr8(Cpu *c, uint16_t addr, uint8_t v) {
    if (addr == 0xFFF0u) {
        fputc((int)v, stdout);
        return;
    }
    if (addr == 0xFFF1u) {
        c->halted    = true;
        c->exit_code = (int)v;
        return;
    }
    if (addr == 0xFFF2u) {
        c->halted    = true;
        c->exit_code = 132;
        return;
    }
    c->mem[addr] = v;
}

static void wr16(Cpu *c, uint16_t addr, uint16_t v) {
    wr8(c, addr, (uint8_t)(v & 0xFFu));
    wr8(c, (uint16_t)(addr + 1u), (uint8_t)((v >> 8u) & 0xFFu));
}

static void push8(Cpu *c, uint8_t v) {
    if (c->emul) {
        c->mem[0x0100u | (c->sp & 0xFFu)] = v;
        c->sp = (uint16_t)(0x0100u | ((c->sp - 1u) & 0xFFu));
    } else {
        c->mem[c->sp] = v;
        c->sp = (uint16_t)(c->sp - 1u);
    }
}

static uint8_t pull8(Cpu *c) {
    if (c->emul) {
        c->sp = (uint16_t)(0x0100u | ((c->sp + 1u) & 0xFFu));
        return c->mem[c->sp];
    }
    c->sp = (uint16_t)(c->sp + 1u);
    return c->mem[c->sp];
}

static void set_nz8(Cpu *c, uint8_t v) {
    c->p = (uint8_t)((c->p & ~(FL_N | FL_Z)) | (v == 0u ? FL_Z : 0u) | (v & 0x80u));
}

static void set_nz16(Cpu *c, uint16_t v) {
    c->p = (uint8_t)((c->p & ~(FL_N | FL_Z)) | (v == 0u ? FL_Z : 0u) | ((v & 0x8000u) ? FL_N : 0u));
}

static uint8_t fetch8(Cpu *c) {
    uint8_t b = c->mem[c->pc];
    c->pc = (uint16_t)(c->pc + 1u);
    return b;
}

static uint16_t fetch16(Cpu *c) {
    uint8_t lo = fetch8(c);
    uint8_t hi = fetch8(c);
    return (uint16_t)((uint16_t)lo | ((uint16_t)hi << 8u));
}

static void do_adc(Cpu *c, uint16_t val) {
    uint32_t cin = (c->p & FL_C) ? 1u : 0u;
    if (is_m16(c)) {
        uint32_t sum = (uint32_t)c->a + (uint32_t)val + cin;
        bool ovf = ((~(c->a ^ val) & (c->a ^ (uint16_t)sum)) & 0x8000u) != 0u;
        c->a = (uint16_t)sum;
        c->p = (uint8_t)((c->p & ~(FL_C | FL_V)) | (sum > 0xFFFFu ? FL_C : 0u) | (ovf ? FL_V : 0u));
        set_nz16(c, c->a);
    } else {
        uint8_t a8 = (uint8_t)(c->a & 0xFFu);
        uint8_t v8 = (uint8_t)(val & 0xFFu);
        uint32_t sum = (uint32_t)a8 + (uint32_t)v8 + cin;
        bool ovf = ((~(a8 ^ v8) & (a8 ^ (uint8_t)sum)) & 0x80u) != 0u;
        c->a = (uint16_t)((c->a & 0xFF00u) | (sum & 0xFFu));
        c->p = (uint8_t)((c->p & ~(FL_C | FL_V)) | (sum > 0xFFu ? FL_C : 0u) | (ovf ? FL_V : 0u));
        set_nz8(c, (uint8_t)sum);
    }
}

static void do_sbc(Cpu *c, uint16_t val) {
    uint16_t inv = (uint16_t)(~(uint32_t)val);
    do_adc(c, is_m16(c) ? inv : (uint16_t)(inv & 0xFFu));
}

static void do_cmp(Cpu *c, uint16_t reg, uint16_t val, bool w16) {
    if (w16) {
        uint32_t diff = (uint32_t)reg - (uint32_t)val;
        c->p = (uint8_t)((c->p & ~FL_C) | (reg >= val ? FL_C : 0u));
        set_nz16(c, (uint16_t)diff);
    } else {
        uint8_t r8 = (uint8_t)(reg & 0xFFu);
        uint8_t v8 = (uint8_t)(val & 0xFFu);
        uint8_t d8 = (uint8_t)(r8 - v8);
        c->p = (uint8_t)((c->p & ~FL_C) | (r8 >= v8 ? FL_C : 0u));
        set_nz8(c, d8);
    }
}

static void do_alu_g1(Cpu *c, uint8_t g1, uint16_t val) {
    bool w16 = is_m16(c);
    switch (g1) {
        case 0u: /* ORA */
            if (w16) { c->a |= val; set_nz16(c, c->a); }
            else { c->a = (uint16_t)((c->a & 0xFF00u) | ((c->a | val) & 0xFFu)); set_nz8(c, (uint8_t)c->a); }
            break;
        case 1u: /* AND */
            if (w16) { c->a &= val; set_nz16(c, c->a); }
            else { c->a = (uint16_t)((c->a & 0xFF00u) | ((c->a & val) & 0xFFu)); set_nz8(c, (uint8_t)c->a); }
            break;
        case 2u: /* EOR */
            if (w16) { c->a ^= val; set_nz16(c, c->a); }
            else { c->a = (uint16_t)((c->a & 0xFF00u) | ((c->a ^ val) & 0xFFu)); set_nz8(c, (uint8_t)c->a); }
            break;
        case 3u: do_adc(c, val); break;
        case 5u: /* LDA */
            if (w16) { c->a = val; set_nz16(c, c->a); }
            else { c->a = (uint16_t)((c->a & 0xFF00u) | (val & 0xFFu)); set_nz8(c, (uint8_t)c->a); }
            break;
        case 6u: do_cmp(c, c->a, val, w16); break;
        case 7u: do_sbc(c, val); break;
        default: break;
    }
}

static uint16_t ea_g1(Cpu *c, uint8_t mode) {
    switch (mode) {
        case 0x05u: return (uint16_t)(c->dp + fetch8(c));
        case 0x15u: {
            uint8_t zp = fetch8(c);
            return c->emul ? (uint16_t)((c->dp & 0xFF00u) | (uint8_t)(zp + (c->x & 0xFFu)))
                           : (uint16_t)(c->dp + zp + c->x);
        }
        case 0x0Du: return fetch16(c);
        case 0x1Du: return (uint16_t)(fetch16(c) + (is_x16(c) ? c->x : (c->x & 0xFFu)));
        case 0x19u: return (uint16_t)(fetch16(c) + (is_x16(c) ? c->y : (c->y & 0xFFu)));
        case 0x11u: {
            uint16_t base = rd16_zp(c, fetch8(c));
            uint32_t ea = (uint32_t)base + (uint32_t)(is_x16(c) ? c->y : (c->y & 0xFFu));
            return (uint16_t)(ea & 0xFFFFu);
        }
        case 0x12u: return rd16_zp(c, fetch8(c));
        default:    return 0u;
    }
}

static void do_branch(Cpu *c, bool cond) {
    int8_t off = (int8_t)fetch8(c);
    if (cond) c->pc = (uint16_t)((int32_t)c->pc + (int32_t)off);
}

static int run_cpu(Cpu *c, uint64_t max_steps) {
    for (uint64_t step = 0u; step < max_steps && !c->halted; ++step) {
        uint8_t op = fetch8(c);
        uint8_t lo = op & 0x1Fu;

        /* Group 1 ALU + LDA/STA (8 ops x addressing modes) */
        if (lo == 0x09u || lo == 0x05u || lo == 0x15u || lo == 0x0Du ||
            lo == 0x1Du || lo == 0x19u || lo == 0x11u || lo == 0x12u) {
            uint8_t g1 = op >> 5u;
            if (lo == 0x12u && c->cpu == CPU_6502) {
                fprintf(stderr, "mos65_as_sim: illegal 65C02 opcode $%02X on NMOS 6502 at $%04X\n",
                        op, (unsigned)(c->pc - 1u));
                return 132;
            }
            if (lo == 0x09u && g1 == 4u) {
                /* 0x89 = BIT #imm (65C02 / 65816) */
                if (c->cpu == CPU_6502) return 132;
                uint16_t iv = is_m16(c) ? fetch16(c) : fetch8(c);
                bool z = is_m16(c) ? ((c->a & iv) == 0u) : (((c->a & iv) & 0xFFu) == 0u);
                c->p = (uint8_t)((c->p & ~FL_Z) | (z ? FL_Z : 0u));
                continue;
            }
            if (lo == 0x09u) {
                uint16_t iv = is_m16(c) ? fetch16(c) : fetch8(c);
                do_alu_g1(c, g1, iv);
                continue;
            }
            uint16_t ea = ea_g1(c, lo);
            if (g1 == 4u) {
                if (is_m16(c)) wr16(c, ea, c->a);
                else           wr8(c, ea, (uint8_t)(c->a & 0xFFu));
            } else {
                uint16_t v = is_m16(c) ? rd16(c, ea) : rd8(c, ea);
                do_alu_g1(c, g1, v);
            }
            continue;
        }

        switch (op) {
            case 0x00u: /* BRK -> trap 132 */
                c->halted    = true;
                c->exit_code = 132;
                break;
            case 0x08u: push8(c, (uint8_t)(c->p | (c->emul ? 0x30u : 0u))); break;
            case 0x28u:
                c->p = pull8(c);
                if (c->emul) c->p |= 0x30u;
                else if (c->p & FL_X) { c->x &= 0xFFu; c->y &= 0xFFu; }
                break;
            case 0x48u:
                if (is_m16(c)) { push8(c, (uint8_t)(c->a >> 8u)); push8(c, (uint8_t)(c->a & 0xFFu)); }
                else           { push8(c, (uint8_t)(c->a & 0xFFu)); }
                break;
            case 0x68u:
                if (is_m16(c)) {
                    uint8_t bl = pull8(c), bh = pull8(c);
                    c->a = (uint16_t)(bl | ((uint16_t)bh << 8u));
                    set_nz16(c, c->a);
                } else {
                    uint8_t bl = pull8(c);
                    c->a = (uint16_t)((c->a & 0xFF00u) | bl);
                    set_nz8(c, bl);
                }
                break;
            case 0xDAu: /* PHX */
                if (c->cpu == CPU_6502) return 132;
                if (is_x16(c)) { push8(c, (uint8_t)(c->x >> 8u)); push8(c, (uint8_t)(c->x & 0xFFu)); }
                else           { push8(c, (uint8_t)(c->x & 0xFFu)); }
                break;
            case 0xFAu: /* PLX */
                if (c->cpu == CPU_6502) return 132;
                if (is_x16(c)) { uint8_t bl = pull8(c), bh = pull8(c); c->x = (uint16_t)(bl | ((uint16_t)bh << 8u)); set_nz16(c, c->x); }
                else           { c->x = pull8(c); set_nz8(c, (uint8_t)c->x); }
                break;
            case 0x5Au: /* PHY */
                if (c->cpu == CPU_6502) return 132;
                if (is_x16(c)) { push8(c, (uint8_t)(c->y >> 8u)); push8(c, (uint8_t)(c->y & 0xFFu)); }
                else           { push8(c, (uint8_t)(c->y & 0xFFu)); }
                break;
            case 0x7Au: /* PLY */
                if (c->cpu == CPU_6502) return 132;
                if (is_x16(c)) { uint8_t bl = pull8(c), bh = pull8(c); c->y = (uint16_t)(bl | ((uint16_t)bh << 8u)); set_nz16(c, c->y); }
                else           { c->y = pull8(c); set_nz8(c, (uint8_t)c->y); }
                break;

            case 0x18u: c->p &= (uint8_t)~FL_C; break;
            case 0x38u: c->p |= FL_C; break;
            case 0x58u: c->p &= (uint8_t)~FL_I; break;
            case 0x78u: c->p |= FL_I; break;
            case 0xB8u: c->p &= (uint8_t)~FL_V; break;
            case 0xD8u: c->p &= (uint8_t)~FL_D; break;
            case 0xF8u: c->p |= FL_D; break;
            case 0xEAu: break; /* NOP */

            /* Branches */
            case 0x10u: do_branch(c, (c->p & FL_N) == 0u); break;
            case 0x30u: do_branch(c, (c->p & FL_N) != 0u); break;
            case 0x50u: do_branch(c, (c->p & FL_V) == 0u); break;
            case 0x70u: do_branch(c, (c->p & FL_V) != 0u); break;
            case 0x90u: do_branch(c, (c->p & FL_C) == 0u); break;
            case 0xB0u: do_branch(c, (c->p & FL_C) != 0u); break;
            case 0xD0u: do_branch(c, (c->p & FL_Z) == 0u); break;
            case 0xF0u: do_branch(c, (c->p & FL_Z) != 0u); break;
            case 0x80u: /* BRA (65C02+) */
                if (c->cpu == CPU_6502) return 132;
                do_branch(c, true);
                break;
            case 0x82u: { /* BRL rel16 (65816) */
                if (c->cpu != CPU_65816) return 132;
                int16_t off = (int16_t)fetch16(c);
                c->pc = (uint16_t)((int32_t)c->pc + (int32_t)off);
                break;
            }

            /* Jumps & Calls */
            case 0x4Cu: c->pc = fetch16(c); break;
            case 0x6Cu: {
                uint16_t ptr = fetch16(c);
                if (c->cpu == CPU_6502 && (ptr & 0xFFu) == 0xFFu) {
                    /* Exact NMOS 6502 page-wrap quirk */
                    uint16_t hi_addr = (uint16_t)(ptr & 0xFF00u);
                    c->pc = (uint16_t)((uint16_t)c->mem[ptr] | ((uint16_t)c->mem[hi_addr] << 8u));
                } else {
                    c->pc = rd16(c, ptr);
                }
                break;
            }
            case 0x7Cu: { /* JMP (abs,X) (65C02+) */
                if (c->cpu == CPU_6502) return 132;
                uint16_t ptr = (uint16_t)(fetch16(c) + (is_x16(c) ? c->x : (c->x & 0xFFu)));
                c->pc = rd16(c, ptr);
                break;
            }
            case 0x20u: { /* JSR abs */
                uint16_t tgt = fetch16(c);
                uint16_t ret = (uint16_t)(c->pc - 1u);
                push8(c, (uint8_t)(ret >> 8u));
                push8(c, (uint8_t)(ret & 0xFFu));
                c->pc = tgt;
                break;
            }
            case 0xFCu: { /* JSR (abs,X) (65816) */
                if (c->cpu != CPU_65816) return 132;
                uint16_t ptr = (uint16_t)(fetch16(c) + (is_x16(c) ? c->x : (c->x & 0xFFu)));
                uint16_t tgt = rd16(c, ptr);
                uint16_t ret = (uint16_t)(c->pc - 1u);
                push8(c, (uint8_t)(ret >> 8u));
                push8(c, (uint8_t)(ret & 0xFFu));
                c->pc = tgt;
                break;
            }
            case 0x60u: { /* RTS */
                uint32_t bl = pull8(c), bh = pull8(c);
                c->pc = (uint16_t)((bl | (bh << 8u)) + 1u);
                break;
            }

            /* Transfers */
            case 0xAAu: /* TAX */
                if (is_x16(c)) { c->x = c->a; set_nz16(c, c->x); }
                else { c->x = c->a & 0xFFu; set_nz8(c, (uint8_t)c->x); }
                break;
            case 0x8Au: /* TXA */
                if (is_m16(c)) { c->a = is_x16(c) ? c->x : (c->x & 0xFFu); set_nz16(c, c->a); }
                else { c->a = (uint16_t)((c->a & 0xFF00u) | (c->x & 0xFFu)); set_nz8(c, (uint8_t)c->a); }
                break;
            case 0xA8u: /* TAY */
                if (is_x16(c)) { c->y = c->a; set_nz16(c, c->y); }
                else { c->y = c->a & 0xFFu; set_nz8(c, (uint8_t)c->y); }
                break;
            case 0x98u: /* TYA */
                if (is_m16(c)) { c->a = is_x16(c) ? c->y : (c->y & 0xFFu); set_nz16(c, c->a); }
                else { c->a = (uint16_t)((c->a & 0xFF00u) | (c->y & 0xFFu)); set_nz8(c, (uint8_t)c->a); }
                break;
            case 0xBAu: /* TSX */
                if (is_x16(c)) { c->x = c->sp; set_nz16(c, c->x); }
                else { c->x = c->sp & 0xFFu; set_nz8(c, (uint8_t)c->x); }
                break;
            case 0x9Au: /* TXS */
                if (c->emul) c->sp = (uint16_t)(0x0100u | (c->x & 0xFFu));
                else c->sp = is_x16(c) ? c->x : (c->x & 0xFFu);
                break;
            case 0x1Bu: /* TCS (65816) */
                if (c->cpu != CPU_65816) return 132;
                c->sp = c->emul ? (uint16_t)(0x0100u | (c->a & 0xFFu)) : c->a;
                break;
            case 0x3Bu: /* TSC (65816) */
                if (c->cpu != CPU_65816) return 132;
                c->a = c->sp;
                set_nz16(c, c->a);
                break;
            case 0xEBu: /* XBA (65816) */
                if (c->cpu != CPU_65816) return 132;
                c->a = (uint16_t)(((c->a & 0xFFu) << 8u) | (c->a >> 8u));
                set_nz8(c, (uint8_t)(c->a & 0xFFu));
                break;
            case 0xFBu: { /* XCE (65816) */
                if (c->cpu != CPU_65816) return 132;
                bool old_c = (c->p & FL_C) != 0u;
                bool old_e = c->emul;
                c->emul = old_c;
                c->p = (uint8_t)((c->p & ~FL_C) | (old_e ? FL_C : 0u));
                if (c->emul) {
                    c->p |= (FL_M | FL_X);
                    c->x &= 0xFFu;
                    c->y &= 0xFFu;
                    c->sp = (uint16_t)(0x0100u | (c->sp & 0xFFu));
                }
                break;
            }
            case 0xE2u: { /* SEP #imm8 (65816) */
                if (c->cpu != CPU_65816) return 132;
                uint8_t mask = fetch8(c);
                if (c->emul) mask &= (uint8_t)~(FL_M | FL_X);
                c->p |= mask;
                if (c->p & FL_X) { c->x &= 0xFFu; c->y &= 0xFFu; }
                break;
            }
            case 0xC2u: { /* REP #imm8 (65816) */
                if (c->cpu != CPU_65816) return 132;
                uint8_t mask = fetch8(c);
                if (c->emul) mask &= (uint8_t)~(FL_M | FL_X);
                c->p &= (uint8_t)~mask;
                break;
            }

            /* Index loads, stores, inc/dec, compares */
            case 0xA2u: /* LDX # */
                if (is_x16(c)) { c->x = fetch16(c); set_nz16(c, c->x); }
                else { c->x = fetch8(c); set_nz8(c, (uint8_t)c->x); }
                break;
            case 0xA0u: /* LDY # */
                if (is_x16(c)) { c->y = fetch16(c); set_nz16(c, c->y); }
                else { c->y = fetch8(c); set_nz8(c, (uint8_t)c->y); }
                break;
            case 0xA6u: { uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                if (is_x16(c)) { c->x = rd16(c, ea); set_nz16(c, c->x); }
                else { c->x = rd8(c, ea); set_nz8(c, (uint8_t)c->x); }
                break; }
            case 0xA4u: { uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                if (is_x16(c)) { c->y = rd16(c, ea); set_nz16(c, c->y); }
                else { c->y = rd8(c, ea); set_nz8(c, (uint8_t)c->y); }
                break; }
            case 0x86u: { uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                if (is_x16(c)) wr16(c, ea, c->x); else wr8(c, ea, (uint8_t)c->x);
                break; }
            case 0x84u: { uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                if (is_x16(c)) wr16(c, ea, c->y); else wr8(c, ea, (uint8_t)c->y);
                break; }
            case 0xE8u: /* INX */
                if (is_x16(c)) { c->x = (uint16_t)(c->x + 1u); set_nz16(c, c->x); }
                else { c->x = (c->x + 1u) & 0xFFu; set_nz8(c, (uint8_t)c->x); }
                break;
            case 0xCAu: /* DEX */
                if (is_x16(c)) { c->x = (uint16_t)(c->x - 1u); set_nz16(c, c->x); }
                else { c->x = (c->x - 1u) & 0xFFu; set_nz8(c, (uint8_t)c->x); }
                break;
            case 0xC8u: /* INY */
                if (is_x16(c)) { c->y = (uint16_t)(c->y + 1u); set_nz16(c, c->y); }
                else { c->y = (c->y + 1u) & 0xFFu; set_nz8(c, (uint8_t)c->y); }
                break;
            case 0x88u: /* DEY */
                if (is_x16(c)) { c->y = (uint16_t)(c->y - 1u); set_nz16(c, c->y); }
                else { c->y = (c->y - 1u) & 0xFFu; set_nz8(c, (uint8_t)c->y); }
                break;
            case 0xE0u: { uint16_t iv = is_x16(c) ? fetch16(c) : fetch8(c); do_cmp(c, c->x, iv, is_x16(c)); break; }
            case 0xC0u: { uint16_t iv = is_x16(c) ? fetch16(c) : fetch8(c); do_cmp(c, c->y, iv, is_x16(c)); break; }
            case 0xE4u: { uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                uint16_t v = is_x16(c) ? rd16(c, ea) : rd8(c, ea); do_cmp(c, c->x, v, is_x16(c)); break; }
            case 0xC4u: { uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                uint16_t v = is_x16(c) ? rd16(c, ea) : rd8(c, ea); do_cmp(c, c->y, v, is_x16(c)); break; }

            /* STZ */
            case 0x64u: {
                if (c->cpu == CPU_6502) return 132;
                uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                if (is_m16(c)) wr16(c, ea, 0u); else wr8(c, ea, 0u);
                break;
            }
            case 0x9Cu: {
                if (c->cpu == CPU_6502) return 132;
                uint16_t ea = fetch16(c);
                if (is_m16(c)) wr16(c, ea, 0u); else wr8(c, ea, 0u);
                break;
            }

            /* Accumulator shifts & inc/dec */
            case 0x0Au: /* ASL A */
                if (is_m16(c)) {
                    c->p = (uint8_t)((c->p & ~FL_C) | ((c->a & 0x8000u) ? FL_C : 0u));
                    c->a = (uint16_t)(c->a << 1u);
                    set_nz16(c, c->a);
                } else {
                    uint8_t v = (uint8_t)c->a;
                    c->p = (uint8_t)((c->p & ~FL_C) | ((v & 0x80u) ? FL_C : 0u));
                    v = (uint8_t)(v << 1u);
                    c->a = (uint16_t)((c->a & 0xFF00u) | v);
                    set_nz8(c, v);
                }
                break;
            case 0x4Au: /* LSR A */
                if (is_m16(c)) {
                    c->p = (uint8_t)((c->p & ~FL_C) | (c->a & 1u));
                    c->a = (uint16_t)(c->a >> 1u);
                    set_nz16(c, c->a);
                } else {
                    uint8_t v = (uint8_t)c->a;
                    c->p = (uint8_t)((c->p & ~FL_C) | (v & 1u));
                    v = (uint8_t)(v >> 1u);
                    c->a = (uint16_t)((c->a & 0xFF00u) | v);
                    set_nz8(c, v);
                }
                break;
            case 0x2Au: { /* ROL A */
                uint16_t cin = (c->p & FL_C) ? 1u : 0u;
                if (is_m16(c)) {
                    c->p = (uint8_t)((c->p & ~FL_C) | ((c->a & 0x8000u) ? FL_C : 0u));
                    c->a = (uint16_t)((c->a << 1u) | cin);
                    set_nz16(c, c->a);
                } else {
                    uint8_t v = (uint8_t)c->a;
                    c->p = (uint8_t)((c->p & ~FL_C) | ((v & 0x80u) ? FL_C : 0u));
                    v = (uint8_t)((v << 1u) | cin);
                    c->a = (uint16_t)((c->a & 0xFF00u) | v);
                    set_nz8(c, v);
                }
                break;
            }
            case 0x6Au: { /* ROR A */
                uint16_t cin = (c->p & FL_C) ? 1u : 0u;
                if (is_m16(c)) {
                    c->p = (uint8_t)((c->p & ~FL_C) | (c->a & 1u));
                    c->a = (uint16_t)((c->a >> 1u) | (cin << 15u));
                    set_nz16(c, c->a);
                } else {
                    uint8_t v = (uint8_t)c->a;
                    c->p = (uint8_t)((c->p & ~FL_C) | (v & 1u));
                    v = (uint8_t)((v >> 1u) | (cin << 7u));
                    c->a = (uint16_t)((c->a & 0xFF00u) | v);
                    set_nz8(c, v);
                }
                break;
            }
            case 0x1Au: /* INC A (65C02+) */
                if (c->cpu == CPU_6502) return 132;
                if (is_m16(c)) { c->a = (uint16_t)(c->a + 1u); set_nz16(c, c->a); }
                else { uint8_t v = (uint8_t)(c->a + 1u); c->a = (uint16_t)((c->a & 0xFF00u) | v); set_nz8(c, v); }
                break;
            case 0x3Au: /* DEC A (65C02+) */
                if (c->cpu == CPU_6502) return 132;
                if (is_m16(c)) { c->a = (uint16_t)(c->a - 1u); set_nz16(c, c->a); }
                else { uint8_t v = (uint8_t)(c->a - 1u); c->a = (uint16_t)((c->a & 0xFF00u) | v); set_nz8(c, v); }
                break;

            /* ZP RMW: ASL, ROL, LSR, ROR, DEC, INC */
            case 0x06u: case 0x26u: case 0x46u: case 0x66u: case 0xC6u: case 0xE6u: {
                uint16_t ea = (uint16_t)(c->dp + fetch8(c));
                uint16_t cin = (c->p & FL_C) ? 1u : 0u;
                if (is_m16(c)) {
                    uint16_t v = rd16(c, ea);
                    if      (op == 0x06u) { c->p = (uint8_t)((c->p & ~FL_C) | ((v & 0x8000u) ? FL_C : 0u)); v = (uint16_t)(v << 1u); }
                    else if (op == 0x26u) { c->p = (uint8_t)((c->p & ~FL_C) | ((v & 0x8000u) ? FL_C : 0u)); v = (uint16_t)((v << 1u) | cin); }
                    else if (op == 0x46u) { c->p = (uint8_t)((c->p & ~FL_C) | (v & 1u)); v = (uint16_t)(v >> 1u); }
                    else if (op == 0x66u) { c->p = (uint8_t)((c->p & ~FL_C) | (v & 1u)); v = (uint16_t)((v >> 1u) | (cin << 15u)); }
                    else if (op == 0xC6u) { v = (uint16_t)(v - 1u); }
                    else                  { v = (uint16_t)(v + 1u); }
                    wr16(c, ea, v);
                    set_nz16(c, v);
                } else {
                    uint8_t v = rd8(c, ea);
                    if      (op == 0x06u) { c->p = (uint8_t)((c->p & ~FL_C) | ((v & 0x80u) ? FL_C : 0u)); v = (uint8_t)(v << 1u); }
                    else if (op == 0x26u) { c->p = (uint8_t)((c->p & ~FL_C) | ((v & 0x80u) ? FL_C : 0u)); v = (uint8_t)((v << 1u) | cin); }
                    else if (op == 0x46u) { c->p = (uint8_t)((c->p & ~FL_C) | (v & 1u)); v = (uint8_t)(v >> 1u); }
                    else if (op == 0x66u) { c->p = (uint8_t)((c->p & ~FL_C) | (v & 1u)); v = (uint8_t)((v >> 1u) | (cin << 7u)); }
                    else if (op == 0xC6u) { v = (uint8_t)(v - 1u); }
                    else                  { v = (uint8_t)(v + 1u); }
                    wr8(c, ea, v);
                    set_nz8(c, v);
                }
                break;
            }

            default:
                fprintf(stderr, "mos65_as_sim: unknown opcode $%02X at $%04X\n",
                        op, (unsigned)(c->pc - 1u));
                return 132;
        }
    }
    if (!c->halted) {
        fprintf(stderr, "mos65_as_sim: step limit exceeded (PC=$%04X)\n", (unsigned)c->pc);
        return 124;
    }
    return c->exit_code;
}

static void wr16_buf(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void wr32_buf(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

/* Emit a standard ELF32 LE ET_REL (EM_MOS = 6502) object from assembled .text chunks. */
static bool emit_elf32_obj(AsmCtx *a, const char *out_path) {
    /* Concatenate all .text chunks into one .text buffer */
    uint32_t text_len = 0u;
    uint32_t *chunk_off = (uint32_t *)calloc((size_t)a->chunk_len + 1u, sizeof(uint32_t));
    if (!chunk_off) abort();
    for (uint32_t i = 0u; i < a->chunk_len; ++i) {
        chunk_off[i] = text_len;
        text_len += a->chunks[i].len;
    }
    uint8_t *text = text_len ? (uint8_t *)calloc(text_len, 1u) : NULL;
    for (uint32_t i = 0u; i < a->chunk_len; ++i) {
        if (a->chunks[i].len > 0u && a->chunks[i].data) {
            memcpy(text + chunk_off[i], a->chunks[i].data, a->chunks[i].len);
        }
    }

    /* Resolve intra-object local/rel8/rel16 relocs; collect external/abs16 relocs for ELF RELA */
    typedef struct { uint32_t off; uint32_t sym; uint32_t rtype; int32_t addend; } ElfRel;
    ElfRel *erels = NULL;
    uint32_t erel_len = 0u, erel_cap = 0u;

    /* Assign ELF symbol indices: 0=NULL, 1..nloc=locals, nloc+1..=globals/weak */
    uint32_t *sym_elf_idx = (uint32_t *)calloc((size_t)a->sym_len + 1u, sizeof(uint32_t));
    uint32_t *order       = (uint32_t *)calloc((size_t)a->sym_len + 1u, sizeof(uint32_t));
    if (!sym_elf_idx || !order) abort();
    uint32_t n_elf_syms = 1u; /* index 0 is STN_UNDEF */
    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (!a->syms[i].is_global && a->syms[i].defined) {
            sym_elf_idx[i] = n_elf_syms;
            order[n_elf_syms++] = i;
        }
    }
    uint32_t first_nonlocal = n_elf_syms;
    for (uint32_t i = 0u; i < a->sym_len; ++i) {
        if (a->syms[i].is_global || !a->syms[i].defined) {
            sym_elf_idx[i] = n_elf_syms;
            order[n_elf_syms++] = i;
        }
    }

    for (uint32_t ci = 0u; ci < a->chunk_len; ++ci) {
        const Chunk *ch = &a->chunks[ci];
        for (uint32_t ri = 0u; ri < ch->rel_len; ++ri) {
            const Reloc *r = &ch->relocs[ri];
            const Sym *sy = &a->syms[r->sym_idx];
            uint32_t pos = chunk_off[ci] + r->off;
            if (r->kind == 3u && sy->defined) {
                int64_t target = (int64_t)(chunk_off[sy->chunk_id] + sy->chunk_off) + r->addend;
                int64_t d = target - (int64_t)(pos + 1u);
                if (d < -128 || d > 127) {
                    fprintf(stderr, "emit_elf32_obj: rel8 overflow (%lld)\n", (long long)d);
                    return false;
                }
                text[pos] = (uint8_t)(int8_t)d;
                continue;
            }
            if (r->kind == 4u && sy->defined) {
                int64_t target = (int64_t)(chunk_off[sy->chunk_id] + sy->chunk_off) + r->addend;
                int64_t d = target - (int64_t)(pos + 2u);
                wr16_buf(text + pos, (uint16_t)(int16_t)d);
                continue;
            }
            uint32_t rt = (r->kind == 0u) ? 2u : (r->kind == 1u) ? 3u : (r->kind == 2u) ? 4u : 5u;
            if (erel_len == erel_cap) {
                uint32_t nc = erel_cap ? erel_cap * 2u : 32u;
                erels = (ElfRel *)realloc(erels, (size_t)nc * sizeof(ElfRel));
                if (!erels) abort();
                erel_cap = nc;
            }
            erels[erel_len].off    = pos;
            erels[erel_len].sym    = sym_elf_idx[r->sym_idx];
            erels[erel_len].rtype  = rt;
            erels[erel_len].addend = r->addend;
            erel_len++;
        }
    }

    /* Build .strtab */
    uint32_t *name_off = (uint32_t *)calloc((size_t)n_elf_syms, sizeof(uint32_t));
    uint32_t str_len = 1u;
    for (uint32_t i = 1u; i < n_elf_syms; ++i) {
        name_off[i] = str_len;
        str_len += (uint32_t)strlen(a->syms[order[i]].name) + 1u;
    }
    uint8_t *strtab = (uint8_t *)calloc(str_len, 1u);
    for (uint32_t i = 1u; i < n_elf_syms; ++i) {
        const char *nm = a->syms[order[i]].name;
        memcpy(strtab + name_off[i], nm, strlen(nm) + 1u);
    }

    static const char shstrtab[] = "\0.text\0.rela.text\0.symtab\0.strtab\0.shstrtab\0";
    uint32_t shstr_len = (uint32_t)sizeof(shstrtab);

    /* Layout: EHDR(52) | .text | pad4 | .rela.text | .symtab | .strtab | .shstrtab | pad4 | SHDRs(6*40) */
    uint32_t off_text  = 52u;
    uint32_t off_rela  = (off_text + text_len + 3u) & ~3u;
    uint32_t rela_sz   = erel_len * 12u;
    uint32_t off_sym   = off_rela + rela_sz;
    uint32_t sym_sz    = n_elf_syms * 16u;
    uint32_t off_str   = off_sym + sym_sz;
    uint32_t off_shstr = off_str + str_len;
    uint32_t off_shdr  = (off_shstr + shstr_len + 3u) & ~3u;
    uint32_t total_sz  = off_shdr + 6u * 40u;

    uint8_t *img = (uint8_t *)calloc(total_sz, 1u);
    if (!img) abort();

    /* ELF32 Header */
    img[0] = 0x7Fu; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 1u; img[5] = 1u; img[6] = 1u;
    wr16_buf(img + 16, 1u);    /* ET_REL */
    wr16_buf(img + 18, 6502u); /* EM_MOS */
    wr32_buf(img + 20, 1u);
    wr32_buf(img + 32, off_shdr);
    wr32_buf(img + 36, a->cpu == CPU_65816 ? 0x10u : (a->cpu == CPU_65C02 ? 0x02u : 0x01u));
    wr16_buf(img + 40, 52u);
    wr16_buf(img + 46, 40u);
    wr16_buf(img + 48, 6u);
    wr16_buf(img + 50, 5u); /* .shstrtab = section 5 */

    if (text_len > 0u) memcpy(img + off_text, text, text_len);
    for (uint32_t i = 0u; i < erel_len; ++i) {
        uint8_t *rp = img + off_rela + i * 12u;
        wr32_buf(rp + 0, erels[i].off);
        wr32_buf(rp + 4, (erels[i].sym << 8u) | (erels[i].rtype & 0xFFu));
        wr32_buf(rp + 8, (uint32_t)erels[i].addend);
    }
    for (uint32_t i = 1u; i < n_elf_syms; ++i) {
        const Sym *sy = &a->syms[order[i]];
        uint8_t *sp = img + off_sym + i * 16u;
        wr32_buf(sp + 0, name_off[i]);
        wr32_buf(sp + 4, sy->defined ? (chunk_off[sy->chunk_id] + sy->chunk_off) : 0u);
        wr32_buf(sp + 8, 0u);
        uint32_t bind = (!sy->is_global && sy->defined) ? 0u : (sy->is_weak ? 2u : 1u);
        sp[12] = (uint8_t)((bind << 4u) | (sy->defined ? 2u : 0u));
        sp[13] = 0u;
        wr16_buf(sp + 14, sy->defined ? 1u : 0u);
    }
    memcpy(img + off_str, strtab, str_len);
    memcpy(img + off_shstr, shstrtab, shstr_len);

    /* Section headers: 0=NULL, 1=.text, 2=.rela.text, 3=.symtab, 4=.strtab, 5=.shstrtab */
    uint8_t *sh = img + off_shdr;
    /* 1: .text */
    wr32_buf(sh + 40 + 0, 1u);  wr32_buf(sh + 40 + 4, 1u);  wr32_buf(sh + 40 + 8, 6u);
    wr32_buf(sh + 40 + 16, off_text); wr32_buf(sh + 40 + 20, text_len); wr32_buf(sh + 40 + 32, 1u);
    /* 2: .rela.text */
    wr32_buf(sh + 80 + 0, 7u);  wr32_buf(sh + 80 + 4, 4u);  wr32_buf(sh + 80 + 8, 0x40u);
    wr32_buf(sh + 80 + 16, off_rela); wr32_buf(sh + 80 + 20, rela_sz);
    wr32_buf(sh + 80 + 24, 3u); wr32_buf(sh + 80 + 28, 1u); wr32_buf(sh + 80 + 32, 4u); wr32_buf(sh + 80 + 36, 12u);
    /* 3: .symtab */
    wr32_buf(sh + 120 + 0, 18u); wr32_buf(sh + 120 + 4, 2u);
    wr32_buf(sh + 120 + 16, off_sym); wr32_buf(sh + 120 + 20, sym_sz);
    wr32_buf(sh + 120 + 24, 4u); wr32_buf(sh + 120 + 28, first_nonlocal); wr32_buf(sh + 120 + 32, 4u); wr32_buf(sh + 120 + 36, 16u);
    /* 4: .strtab */
    wr32_buf(sh + 160 + 0, 26u); wr32_buf(sh + 160 + 4, 3u);
    wr32_buf(sh + 160 + 16, off_str); wr32_buf(sh + 160 + 20, str_len); wr32_buf(sh + 160 + 32, 1u);
    /* 5: .shstrtab */
    wr32_buf(sh + 200 + 0, 34u); wr32_buf(sh + 200 + 4, 3u);
    wr32_buf(sh + 200 + 16, off_shstr); wr32_buf(sh + 200 + 20, shstr_len); wr32_buf(sh + 200 + 32, 1u);

    FILE *of = fopen(out_path, "wb");
    bool ok = of && fwrite(img, 1u, total_sz, of) == total_sz;
    if (of) fclose(of);
    free(img); free(strtab); free(name_off); free(erels);
    free(sym_elf_idx); free(order); free(text); free(chunk_off);
    return ok;
}

static bool write_ihx(const char *path, const uint8_t mem[65536], uint16_t entry_pc) {
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    /* Emit populated pages + RESET vector at $FFFC:$FFFD */
    uint8_t copy[65536];
    memcpy(copy, mem, 65536u);
    copy[0xFFFCu] = (uint8_t)(entry_pc & 0xFFu);
    copy[0xFFFDu] = (uint8_t)((entry_pc >> 8u) & 0xFFu);
    for (uint32_t addr = 0u; addr < 65536u; addr += 16u) {
        bool any = false;
        for (uint32_t k = 0u; k < 16u; ++k) if (copy[addr + k] != 0u) { any = true; break; }
        if (!any) continue;
        uint32_t csum = 16u + ((addr >> 8u) & 0xFFu) + (addr & 0xFFu);
        fprintf(fp, ":10%04X00", addr);
        for (uint32_t k = 0u; k < 16u; ++k) {
            fprintf(fp, "%02X", (unsigned)copy[addr + k]);
            csum += copy[addr + k];
        }
        fprintf(fp, "%02X\n", (unsigned)((0u - csum) & 0xFFu));
    }
    fputs(":00000001FF\n", fp);
    fclose(fp);
    return true;
}

static bool write_bin(const char *path, const uint8_t mem[65536], uint16_t entry_pc) {
    uint8_t copy[65536];
    memcpy(copy, mem, 65536u);
    copy[0xFFFCu] = (uint8_t)(entry_pc & 0xFFu);
    copy[0xFFFDu] = (uint8_t)((entry_pc >> 8u) & 0xFFu);
    FILE *fp = fopen(path, "wb");
    bool ok = fp && fwrite(copy, 1u, 65536u, fp) == 65536u;
    if (fp) fclose(fp);
    return ok;
}

int main(int argc, char **argv) {
    CpuMode cpu = CPU_6502;
    bool asm_only = false;
    const char *elf_path = NULL;
    const char *emit_obj = NULL;
    const char *emit_ihx = NULL;
    const char *emit_bin = NULL;
    uint64_t max_steps = 80000000ULL;
    const char *files[64];
    int nfiles = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--cpu=6502") == 0) cpu = CPU_6502;
        else if (strcmp(argv[i], "--cpu=65c02") == 0) cpu = CPU_65C02;
        else if (strcmp(argv[i], "--cpu=65816") == 0) cpu = CPU_65816;
        else if (strcmp(argv[i], "--assemble-only") == 0) asm_only = true;
        else if (strcmp(argv[i], "--elf") == 0 && i + 1 < argc) elf_path = argv[++i];
        else if (strcmp(argv[i], "--emit-obj") == 0 && i + 1 < argc) emit_obj = argv[++i];
        else if (strcmp(argv[i], "--emit-ihx") == 0 && i + 1 < argc) emit_ihx = argv[++i];
        else if (strcmp(argv[i], "--emit-bin") == 0 && i + 1 < argc) emit_bin = argv[++i];
        else if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) max_steps = strtoull(argv[++i], NULL, 10);
        else if (nfiles < 64) files[nfiles++] = argv[i];
    }

    Cpu *cpu_st = (Cpu *)calloc(1u, sizeof(Cpu));
    if (!cpu_st) abort();
    cpu_st->cpu  = cpu;
    cpu_st->emul = true;
    cpu_st->sp   = 0x01FFu;
    cpu_st->p    = (uint8_t)(FL_M | FL_X | FL_I);

    if (elf_path) {
        if (!load_elf32(elf_path, cpu_st->mem, &cpu_st->pc)) {
            free(cpu_st);
            return 1;
        }
        if (emit_ihx || emit_bin) {
            bool ok = true;
            if (emit_ihx) ok = ok && write_ihx(emit_ihx, cpu_st->mem, cpu_st->pc);
            if (emit_bin) ok = ok && write_bin(emit_bin, cpu_st->mem, cpu_st->pc);
            free(cpu_st);
            return ok ? 0 : 1;
        }
        int rc = run_cpu(cpu_st, max_steps);
        fflush(stdout);
        free(cpu_st);
        return rc;
    }

    AsmCtx a;
    memset(&a, 0, sizeof(a));
    a.cpu = cpu;
    for (int i = 0; i < nfiles; ++i) {
        if (!assemble_file(&a, files[i], i)) {
            free(cpu_st);
            return 1;
        }
    }
    if (emit_obj) {
        bool ok = emit_elf32_obj(&a, emit_obj);
        free(cpu_st);
        return ok ? 0 : 1;
    }
    if (asm_only) {
        free(cpu_st);
        return 0;
    }
    if (!link_and_load(&a, cpu_st->mem, &cpu_st->pc)) {
        free(cpu_st);
        return 1;
    }
    if (emit_ihx || emit_bin) {
        bool ok = true;
        if (emit_ihx) ok = ok && write_ihx(emit_ihx, cpu_st->mem, cpu_st->pc);
        if (emit_bin) ok = ok && write_bin(emit_bin, cpu_st->mem, cpu_st->pc);
        free(cpu_st);
        return ok ? 0 : 1;
    }
    int rc = run_cpu(cpu_st, max_steps);
    fflush(stdout);
    free(cpu_st);
    return rc;
}
