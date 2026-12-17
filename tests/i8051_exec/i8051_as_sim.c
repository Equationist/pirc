/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Self-contained strict-C99 Intel 8051 (MCS-51) Two-Pass Assembler, Garbage-Collecting
 * Linker, and Exact Intel MCS-51 Machine-Cycle Simulator (AT89C51 / Table 2-1 timing).
 *
 * Usage:
 *   i8051_as_sim [--max-steps N] [--cycles] [--assemble-only] file1.s [file2.s ...]
 *
 * Memory Map:
 *   CODE ROM : 64 KiB (0x0000..0xFFFF) — 0x0000 has 3-byte `LJMP _start` reset vector.
 *   XDATA RAM: 64 KiB (0x0000..0xFFFF) — 0x0010+ holds .rodata / .data / .bss,
 *              SPX stack grows down from 0xFC00.
 *              MMIO 0xFFF0 (write): stdout putchar
 *              MMIO 0xFFF1 (write): clean exit(val & 0xFF)
 *              MMIO 0xFFF2 (write) or opcode 0xA5: trap exit(132)
 *   IRAM     : 256 bytes (0x00..0x7F direct/indirect; 0x80..0xFF indirect/SP stack)
 *   SFR      : 128 bytes (0x80..0xFF direct: SP=0x81, DPL=0x82, DPH=0x83, IE=0xA8,
 *              PSW=0xD0, ACC=0xE0, B=0xF0)
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Section Buffers, Chunks (for --gc-sections), Symbols, and Fixups
 * ========================================================================= */

typedef enum { SEC_CODE = 0, SEC_RODATA = 1, SEC_DATA = 2, SEC_BSS = 3, SEC_IGNORE = 4 } SecKind;

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    uint32_t base;
} SecBuf;

static void sec_ensure(SecBuf *s, size_t extra) {
    if (s->len + extra <= s->cap) return;
    size_t ncap = s->cap ? s->cap * 2u : 128u;
    while (ncap < s->len + extra) ncap *= 2u;
    uint8_t *nd = (uint8_t *)realloc(s->data, ncap);
    if (!nd) abort();
    s->data = nd;
    s->cap  = ncap;
}

static void sec_u8(SecBuf *s, uint8_t v) {
    sec_ensure(s, 1u);
    s->data[s->len++] = v;
}

static void sec_u16_le(SecBuf *s, uint16_t v) {
    sec_ensure(s, 2u);
    s->data[s->len++] = (uint8_t)(v & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void sec_u32_le(SecBuf *s, uint32_t v) {
    sec_ensure(s, 4u);
    s->data[s->len++] = (uint8_t)(v & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 8u) & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 16u) & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void sec_align(SecBuf *s, size_t al, uint8_t pad) {
    if (al <= 1u) return;
    while ((s->len & (al - 1u)) != 0u) sec_u8(s, pad);
}

typedef struct {
    SecKind  sec;
    SecBuf   buf;
    size_t   align;
    uint32_t out_off;
    bool     live;
    int      file_id;
} Chunk;

typedef struct {
    char    *name;
    char    *alias_of;
    int      file_id; /* -1 for global/weak, >= 0 for file-local */
    int      chunk_id;
    uint32_t chunk_off;
    SecKind  sec;
    bool     defined;
    bool     is_weak;
    bool     is_global;
    bool     is_func;
} Sym;

typedef struct {
    int      file_id;
    int      num;
    int      chunk_id;
    uint32_t chunk_off;
} NumLabel;

typedef enum {
    FIX_ABS16_BE = 0,
    FIX_ABS16_LE,
    FIX_ABS32_LE,
    FIX_LO8,
    FIX_HI8,
    FIX_REL8,
    FIX_AJMP11
} FixKind;

typedef struct {
    FixKind  kind;
    int      chunk_id;
    uint32_t chunk_off;
    uint32_t pc_after;
    char    *sym;
    char    *sub_sym;
    int      num_lbl;
    int      num_dir;
    uint32_t num_src_off;
    int      file_id;
    int64_t  addend;
    int      line;
} Fixup;

static SecBuf    g_secs[4];
static Chunk    *g_chunks = NULL;
static int       g_nchunks = 0, g_chunk_cap = 0;
static Sym      *g_syms = NULL;
static size_t    g_nsyms = 0u, g_sym_cap = 0u;
static NumLabel *g_nlabels = NULL;
static size_t    g_nnlabels = 0u, g_nlabel_cap = 0u;
static Fixup    *g_fixups = NULL;
static size_t    g_nfixups = 0u, g_fixup_cap = 0u;

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1u;
    char *p = (char *)malloc(n);
    if (!p) abort();
    memcpy(p, s, n);
    return p;
}

static bool is_local_name(const char *s) {
    return s[0] == '.' && s[1] == 'L';
}

static int new_chunk(SecKind sec, size_t align, int file_id) {
    if (g_nchunks == g_chunk_cap) {
        g_chunk_cap = g_chunk_cap ? g_chunk_cap * 2 : 128;
        g_chunks = (Chunk *)realloc(g_chunks, (size_t)g_chunk_cap * sizeof(Chunk));
        if (!g_chunks) abort();
    }
    int id = g_nchunks++;
    memset(&g_chunks[id], 0, sizeof(Chunk));
    g_chunks[id].sec     = sec;
    g_chunks[id].align   = (align > 0u) ? align : 1u;
    g_chunks[id].file_id = file_id;
    return id;
}

static Sym *find_sym(const char *name, int file_id) {
    for (size_t i = 0u; i < g_nsyms; ++i) {
        if (strcmp(g_syms[i].name, name) == 0 && g_syms[i].file_id == file_id) {
            return &g_syms[i];
        }
    }
    return NULL;
}

static Sym *get_or_add_sym(const char *name, int file_id) {
    Sym *s = find_sym(name, file_id);
    if (s) return s;
    if (g_nsyms == g_sym_cap) {
        g_sym_cap = g_sym_cap ? g_sym_cap * 2u : 256u;
        g_syms = (Sym *)realloc(g_syms, g_sym_cap * sizeof(Sym));
        if (!g_syms) abort();
    }
    s = &g_syms[g_nsyms++];
    memset(s, 0, sizeof(*s));
    s->name     = xstrdup(name);
    s->file_id  = file_id;
    s->chunk_id = -1;
    return s;
}

static void add_num_label(int file_id, int num, int chunk_id, uint32_t off) {
    if (g_nnlabels == g_nlabel_cap) {
        g_nlabel_cap = g_nlabel_cap ? g_nlabel_cap * 2u : 256u;
        g_nlabels = (NumLabel *)realloc(g_nlabels, g_nlabel_cap * sizeof(NumLabel));
        if (!g_nlabels) abort();
    }
    NumLabel *nl = &g_nlabels[g_nnlabels++];
    nl->file_id   = file_id;
    nl->num       = num;
    nl->chunk_id  = chunk_id;
    nl->chunk_off = off;
}

static void add_fixup(FixKind kind, int chunk_id, uint32_t off, uint32_t pc_after,
                      const char *sym, const char *sub_sym, int file_id,
                      int64_t addend, int line) {
    if (g_nfixups == g_fixup_cap) {
        g_fixup_cap = g_fixup_cap ? g_fixup_cap * 2u : 512u;
        g_fixups = (Fixup *)realloc(g_fixups, g_fixup_cap * sizeof(Fixup));
        if (!g_fixups) abort();
    }
    Fixup *fx = &g_fixups[g_nfixups++];
    memset(fx, 0, sizeof(*fx));
    fx->kind      = kind;
    fx->chunk_id  = chunk_id;
    fx->chunk_off = off;
    fx->pc_after  = pc_after;
    fx->sym       = sym ? xstrdup(sym) : NULL;
    fx->sub_sym   = sub_sym ? xstrdup(sub_sym) : NULL;
    fx->num_lbl   = -1;
    fx->file_id   = file_id;
    fx->addend    = addend;
    fx->line      = line;
}

static void add_num_fixup(FixKind kind, int chunk_id, uint32_t off, uint32_t pc_after,
                          int num, int dir, uint32_t src_off, int file_id, int line) {
    if (g_nfixups == g_fixup_cap) {
        g_fixup_cap = g_fixup_cap ? g_fixup_cap * 2u : 512u;
        g_fixups = (Fixup *)realloc(g_fixups, g_fixup_cap * sizeof(Fixup));
        if (!g_fixups) abort();
    }
    Fixup *fx = &g_fixups[g_nfixups++];
    memset(fx, 0, sizeof(*fx));
    fx->kind        = kind;
    fx->chunk_id    = chunk_id;
    fx->chunk_off   = off;
    fx->pc_after    = pc_after;
    fx->num_lbl     = num;
    fx->num_dir     = dir;
    fx->num_src_off = src_off;
    fx->file_id     = file_id;
    fx->line        = line;
}

/* =========================================================================
 * Parsing Utilities
 * ========================================================================= */

static void skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r') (*p)++;
}

static void strip_comment(char *line) {
    bool in_str = false;
    for (size_t i = 0u; line[i]; ++i) {
        if (line[i] == '"' && (i == 0u || line[i - 1u] != '\\')) {
            in_str = !in_str;
            continue;
        }
        if (in_str) continue;
        if (line[i] == ';' || (line[i] == '/' && line[i + 1u] == '/')) {
            line[i] = '\0';
            break;
        }
    }
    size_t len = strlen(line);
    while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r' ||
                        line[len - 1u] == ' '  || line[len - 1u] == '\t')) {
        line[--len] = '\0';
    }
}

static bool ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool parse_ident(const char **p, char *buf, size_t cap) {
    skip_ws(p);
    const char *s = *p;
    size_t n = 0u;
    if (*s == '"') {
        s++;
        while (*s && *s != '"') {
            if (*s == '\\' && s[1]) s++;
            if (n + 1u < cap) buf[n++] = *s;
            s++;
        }
        if (*s == '"') s++;
        buf[n] = '\0';
        *p = s;
        return n > 0u;
    }
    while (*s && (isalnum((unsigned char)*s) || *s == '_' || *s == '.' || *s == '$' || *s == '@')) {
        if (n + 1u < cap) buf[n++] = *s;
        s++;
    }
    buf[n] = '\0';
    *p = s;
    return n > 0u;
}

static bool parse_int_literal(const char *s, int64_t *out) {
    if (!s || !s[0]) return false;
    char *end = NULL;
    int base = 10;
    const char *q = s;
    bool neg = false;
    if (*q == '-') { neg = true; q++; }
    else if (*q == '+') { q++; }
    if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) { base = 16; q += 2; }
    else if (q[0] == '0' && (q[1] == 'b' || q[1] == 'B')) { base = 2; q += 2; }
    if (!*q) return false;
    uint64_t v = strtoull(q, &end, base);
    if (!end || *end != '\0') return false;
    *out = neg ? -(int64_t)v : (int64_t)v;
    return true;
}

typedef struct {
    bool    has_sym;
    bool    has_sub_sym;
    bool    is_num_lbl;
    int     num_lbl;
    int     num_dir;
    char    sym[256];
    char    sub_sym[256];
    int64_t addend;
} Expr;

static bool parse_expr(const char *raw, Expr *out) {
    memset(out, 0, sizeof(*out));
    char tmp[512];
    const char *p = raw;
    skip_ws(&p);
    size_t len = strlen(p);
    while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t')) len--;
    if (len == 0u || len >= sizeof(tmp)) return false;
    memcpy(tmp, p, len);
    tmp[len] = '\0';

    while (tmp[0] == '(' && tmp[len - 1u] == ')') {
        int depth = 0;
        bool wraps = true;
        for (size_t i = 0u; i < len - 1u; ++i) {
            if (tmp[i] == '(') depth++;
            else if (tmp[i] == ')') { depth--; if (depth == 0) { wraps = false; break; } }
        }
        if (!wraps) break;
        memmove(tmp, tmp + 1, len - 2u);
        len -= 2u;
        tmp[len] = '\0';
    }

    int64_t iv = 0;
    if (parse_int_literal(tmp, &iv)) {
        out->addend = iv;
        return true;
    }

    if (isdigit((unsigned char)tmp[0]) && len >= 2u &&
        (tmp[len - 1u] == 'f' || tmp[len - 1u] == 'b' ||
         tmp[len - 1u] == 'F' || tmp[len - 1u] == 'B')) {
        bool all_d = true;
        for (size_t i = 0u; i < len - 1u; ++i) {
            if (!isdigit((unsigned char)tmp[i])) { all_d = false; break; }
        }
        if (all_d) {
            out->is_num_lbl = true;
            out->num_lbl    = atoi(tmp);
            out->num_dir    = (tmp[len - 1u] == 'f' || tmp[len - 1u] == 'F') ? 1 : -1;
            return true;
        }
    }

    const char *q = tmp;
    if (!parse_ident(&q, out->sym, sizeof(out->sym))) return false;
    out->has_sym = true;
    skip_ws(&q);
    while (*q == '+' || *q == '-') {
        int sign = (*q++ == '+') ? 1 : -1;
        skip_ws(&q);
        while (*q == '+' || *q == '-') {
            if (*q == '-') sign = -sign;
            q++;
            skip_ws(&q);
        }
        char rhs[256];
        size_t rn = 0u;
        const char *rq = q;
        if (*rq == '"') {
            parse_ident(&rq, rhs, sizeof(rhs));
            q = rq;
        } else {
            while (*rq && *rq != '+' && *rq != '-' && *rq != ' ' && *rq != '\t') {
                if (rn + 1u < sizeof(rhs)) rhs[rn++] = *rq;
                rq++;
            }
            rhs[rn] = '\0';
            q = rq;
        }
        int64_t rv = 0;
        if (parse_int_literal(rhs, &rv)) {
            out->addend += (sign > 0) ? rv : -rv;
        } else if (sign < 0 && !out->has_sub_sym && rhs[0]) {
            out->has_sub_sym = true;
            snprintf(out->sub_sym, sizeof(out->sub_sym), "%s", rhs);
        } else {
            return false;
        }
        skip_ws(&q);
    }
    return *q == '\0';
}

static int split_operands(const char *s, char ops[4][256]) {
    int cnt = 0;
    const char *p = s;
    skip_ws(&p);
    if (!*p) return 0;
    while (*p && cnt < 4) {
        skip_ws(&p);
        size_t n = 0u;
        bool in_q = false;
        int paren = 0;
        while (*p) {
            if (*p == '"' && (n == 0u || p[-1] != '\\')) in_q = !in_q;
            else if (!in_q) {
                if (*p == '(') paren++;
                else if (*p == ')') paren--;
                else if (*p == ',' && paren == 0) { p++; break; }
            }
            if (n + 1u < 256u) ops[cnt][n++] = *p;
            p++;
        }
        while (n > 0u && (ops[cnt][n - 1u] == ' ' || ops[cnt][n - 1u] == '\t')) n--;
        ops[cnt][n] = '\0';
        cnt++;
    }
    return cnt;
}

/* =========================================================================
 * MCS-51 Operand Classification
 * ========================================================================= */

static int parse_rn(const char *s) {
    if ((s[0] == 'r' || s[0] == 'R') && s[1] >= '0' && s[1] <= '7' && s[2] == '\0') {
        return s[1] - '0';
    }
    return -1;
}

static int parse_at_ri(const char *s) {
    if (s[0] == '@' && (s[1] == 'r' || s[1] == 'R') && (s[2] == '0' || s[2] == '1') && s[3] == '\0') {
        return s[2] - '0';
    }
    return -1;
}

static bool parse_direct(const char *s, uint8_t *out) {
    if (ieq(s, "ACC"))  { *out = 0xE0u; return true; }
    if (ieq(s, "B"))    { *out = 0xF0u; return true; }
    if (ieq(s, "PSW"))  { *out = 0xD0u; return true; }
    if (ieq(s, "SP"))   { *out = 0x81u; return true; }
    if (ieq(s, "DPL"))  { *out = 0x82u; return true; }
    if (ieq(s, "DPH"))  { *out = 0x83u; return true; }
    if (ieq(s, "IE"))   { *out = 0xA8u; return true; }
    if (ieq(s, "P0"))   { *out = 0x80u; return true; }
    if (ieq(s, "P1"))   { *out = 0x90u; return true; }
    if (ieq(s, "P2"))   { *out = 0xA0u; return true; }
    if (ieq(s, "P3"))   { *out = 0xB0u; return true; }
    if ((s[0] == 'a' || s[0] == 'A') && (s[1] == 'r' || s[1] == 'R') &&
        s[2] >= '0' && s[2] <= '7' && s[3] == '\0') {
        *out = (uint8_t)(s[2] - '0');
        return true;
    }
    int64_t v = 0;
    if (parse_int_literal(s, &v) && v >= 0 && v <= 255) {
        *out = (uint8_t)v;
        return true;
    }
    return false;
}

static bool parse_bit(const char *s, uint8_t *out, bool *out_neg) {
    *out_neg = false;
    if (s[0] == '/') { *out_neg = true; s++; }
    if (ieq(s, "CY") || ieq(s, "C"))  { *out = 0xD7u; return true; }
    if (ieq(s, "OV"))                 { *out = 0xD2u; return true; }
    if (ieq(s, "EA"))                 { *out = 0xAFu; return true; }
    const char *dot = strchr(s, '.');
    if (dot && dot[1] >= '0' && dot[1] <= '7' && dot[2] == '\0') {
        char base_s[64];
        size_t bl = (size_t)(dot - s);
        if (bl < sizeof(base_s)) {
            memcpy(base_s, s, bl);
            base_s[bl] = '\0';
            uint8_t baddr = 0u;
            if (parse_direct(base_s, &baddr)) {
                uint8_t bit = (uint8_t)(dot[1] - '0');
                if (baddr >= 0x20u && baddr <= 0x2Fu) {
                    *out = (uint8_t)(((baddr - 0x20u) << 3u) | bit);
                    return true;
                }
                if (baddr >= 0x80u && (baddr & 7u) == 0u) {
                    *out = (uint8_t)(baddr | bit);
                    return true;
                }
            }
        }
    }
    int64_t v = 0;
    if (parse_int_literal(s, &v) && v >= 0 && v <= 255) {
        *out = (uint8_t)v;
        return true;
    }
    return false;
}

typedef enum { IMM_CONST = 0, IMM_LO8, IMM_HI8, IMM_SYM16 } ImmKind;

typedef struct {
    ImmKind kind;
    int64_t val;
    Expr    expr;
} ImmOp;

static bool parse_imm_op(const char *s, ImmOp *out) {
    memset(out, 0, sizeof(*out));
    if (s[0] != '#') return false;
    s++;
    skip_ws(&s);
    if ((strncmp(s, "lo(", 3u) == 0 || strncmp(s, "LO(", 3u) == 0)) {
        size_t l = strlen(s);
        if (l < 5u || s[l - 1u] != ')') return false;
        char inner[256];
        if (l - 4u >= sizeof(inner)) return false;
        memcpy(inner, s + 3u, l - 4u);
        inner[l - 4u] = '\0';
        if (!parse_expr(inner, &out->expr)) return false;
        out->kind = out->expr.has_sym ? IMM_LO8 : IMM_CONST;
        out->val  = out->expr.addend & 0xFF;
        return true;
    }
    if ((strncmp(s, "hi(", 3u) == 0 || strncmp(s, "HI(", 3u) == 0)) {
        size_t l = strlen(s);
        if (l < 5u || s[l - 1u] != ')') return false;
        char inner[256];
        if (l - 4u >= sizeof(inner)) return false;
        memcpy(inner, s + 3u, l - 4u);
        inner[l - 4u] = '\0';
        if (!parse_expr(inner, &out->expr)) return false;
        out->kind = out->expr.has_sym ? IMM_HI8 : IMM_CONST;
        out->val  = (out->expr.addend >> 8) & 0xFF;
        return true;
    }
    if (!parse_expr(s, &out->expr)) return false;
    if (!out->expr.has_sym) {
        out->kind = IMM_CONST;
        out->val  = out->expr.addend;
    } else {
        out->kind = IMM_SYM16;
    }
    return true;
}

static void emit_imm8(int cid, const ImmOp *imm, int file_id, int line) {
    SecBuf *sb = &g_chunks[cid].buf;
    uint32_t off = (uint32_t)sb->len;
    if (imm->kind == IMM_CONST) {
        sec_u8(sb, (uint8_t)(imm->val & 0xFF));
    } else if (imm->kind == IMM_LO8) {
        sec_u8(sb, 0u);
        add_fixup(FIX_LO8, cid, off, off + 1u, imm->expr.sym,
                  imm->expr.has_sub_sym ? imm->expr.sub_sym : NULL,
                  file_id, imm->expr.addend, line);
    } else if (imm->kind == IMM_HI8) {
        sec_u8(sb, 0u);
        add_fixup(FIX_HI8, cid, off, off + 1u, imm->expr.sym,
                  imm->expr.has_sub_sym ? imm->expr.sub_sym : NULL,
                  file_id, imm->expr.addend, line);
    } else {
        fprintf(stderr, "i8051_as: line %d: 16-bit symbol immediate in 8-bit slot\n", line);
        exit(1);
    }
}

static void emit_rel8_target(int cid, const char *tgt, int file_id, int line) {
    SecBuf *sb = &g_chunks[cid].buf;
    uint32_t off = (uint32_t)sb->len;
    sec_u8(sb, 0u);
    Expr ex;
    if (!parse_expr(tgt, &ex)) {
        fprintf(stderr, "i8051_as: line %d: invalid branch target '%s'\n", line, tgt);
        exit(1);
    }
    if (ex.is_num_lbl) {
        add_num_fixup(FIX_REL8, cid, off, off + 1u, ex.num_lbl, ex.num_dir, off, file_id, line);
    } else if (ex.has_sym) {
        add_fixup(FIX_REL8, cid, off, off + 1u, ex.sym, NULL, file_id, ex.addend, line);
    } else {
        sb->data[off] = (uint8_t)(ex.addend & 0xFF);
    }
}

static void emit_abs16_be_target(int cid, const char *tgt, int file_id, int line) {
    SecBuf *sb = &g_chunks[cid].buf;
    uint32_t off = (uint32_t)sb->len;
    sec_u8(sb, 0u);
    sec_u8(sb, 0u);
    Expr ex;
    if (!parse_expr(tgt, &ex)) {
        fprintf(stderr, "i8051_as: line %d: invalid 16-bit target '%s'\n", line, tgt);
        exit(1);
    }
    if (ex.is_num_lbl) {
        add_num_fixup(FIX_ABS16_BE, cid, off, off + 2u, ex.num_lbl, ex.num_dir, off, file_id, line);
    } else if (ex.has_sym) {
        add_fixup(FIX_ABS16_BE, cid, off, off + 2u, ex.sym, NULL, file_id, ex.addend, line);
    } else {
        uint16_t v = (uint16_t)(ex.addend & 0xFFFF);
        sb->data[off]      = (uint8_t)((v >> 8u) & 0xFFu);
        sb->data[off + 1u] = (uint8_t)(v & 0xFFu);
    }
}

/* =========================================================================
 * Pass 1: Assemble Single Input File into Per-Symbol Chunks
 * ========================================================================= */

static void emit_cstr_bytes(SecBuf *sb, const char *p, bool add_nul, int line) {
    skip_ws(&p);
    if (*p != '"') {
        fprintf(stderr, "i8051_as: line %d: expected string literal\n", line);
        exit(1);
    }
    p++;
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (*p == 'n')      { sec_u8(sb, '\n'); p++; }
            else if (*p == 'r') { sec_u8(sb, '\r'); p++; }
            else if (*p == 't') { sec_u8(sb, '\t'); p++; }
            else if (*p == '\\'){ sec_u8(sb, '\\'); p++; }
            else if (*p == '"') { sec_u8(sb, '"');  p++; }
            else if (*p == 'a') { sec_u8(sb, '\a'); p++; }
            else if (*p == 'b') { sec_u8(sb, '\b'); p++; }
            else if (*p == 'f') { sec_u8(sb, '\f'); p++; }
            else if (*p == 'v') { sec_u8(sb, '\v'); p++; }
            else if (*p == 'x') {
                p++;
                unsigned val = 0u;
                while (isxdigit((unsigned char)*p)) {
                    unsigned d = (unsigned)((*p >= '0' && *p <= '9') ? (*p - '0')
                                 : (tolower((unsigned char)*p) - 'a' + 10));
                    val = (val << 4u) | d;
                    p++;
                }
                sec_u8(sb, (uint8_t)(val & 0xFFu));
            } else if (*p >= '0' && *p <= '7') {
                unsigned val = 0u;
                for (int k = 0; k < 3 && *p >= '0' && *p <= '7'; ++k) {
                    val = (val << 3u) | (unsigned)(*p - '0');
                    p++;
                }
                sec_u8(sb, (uint8_t)(val & 0xFFu));
            } else {
                sec_u8(sb, (uint8_t)*p++);
            }
        } else {
            sec_u8(sb, (uint8_t)*p++);
        }
    }
    if (add_nul) sec_u8(sb, 0u);
}

static void assemble_alu_a(int cid, uint8_t base_op, const char *src, int file_id, int line) {
    SecBuf *sb = &g_chunks[cid].buf;
    ImmOp imm;
    uint8_t dir = 0u;
    int rn = parse_rn(src);
    int ri = parse_at_ri(src);
    if (parse_imm_op(src, &imm)) {
        sec_u8(sb, (uint8_t)(base_op + 0u));
        emit_imm8(cid, &imm, file_id, line);
    } else if (rn >= 0) {
        sec_u8(sb, (uint8_t)(base_op + 4u + (uint8_t)rn));
    } else if (ri >= 0) {
        sec_u8(sb, (uint8_t)(base_op + 2u + (uint8_t)ri));
    } else if (parse_direct(src, &dir)) {
        sec_u8(sb, (uint8_t)(base_op + 1u));
        sec_u8(sb, dir);
    } else {
        fprintf(stderr, "i8051_as: line %d: invalid ALU operand '%s'\n", line, src);
        exit(1);
    }
}

static int ensure_active_chunk(SecKind cur_sec, int *cur_cid, size_t *pending_align, int file_id) {
    if (*cur_cid < 0 || g_chunks[*cur_cid].sec != cur_sec) {
        *cur_cid = new_chunk(cur_sec, *pending_align, file_id);
        *pending_align = 1u;
    }
    return *cur_cid;
}

static void define_label(const char *lbl, SecKind cur_sec, int *cur_cid, size_t *pending_align, int file_id) {
    if (cur_sec == SEC_IGNORE) return;
    size_t nl = strlen(lbl);
    bool is_num = (nl > 0u);
    for (size_t k = 0u; k < nl; ++k) {
        if (!isdigit((unsigned char)lbl[k])) { is_num = false; break; }
    }
    if (is_num) {
        int cid = ensure_active_chunk(cur_sec, cur_cid, pending_align, file_id);
        add_num_label(file_id, atoi(lbl), cid, (uint32_t)g_chunks[cid].buf.len);
        return;
    }
    if (is_local_name(lbl)) {
        int cid = ensure_active_chunk(cur_sec, cur_cid, pending_align, file_id);
        Sym *s = get_or_add_sym(lbl, file_id);
        s->chunk_id  = cid;
        s->chunk_off = (uint32_t)g_chunks[cid].buf.len;
        s->sec       = cur_sec;
        s->defined   = true;
        return;
    }
    /* Non-local label: start a fresh GC chunk unless current chunk in cur_sec is empty! */
    if (*cur_cid < 0 || g_chunks[*cur_cid].sec != cur_sec || g_chunks[*cur_cid].buf.len > 0u) {
        *cur_cid = new_chunk(cur_sec, *pending_align, file_id);
        *pending_align = 1u;
    } else if (*pending_align > g_chunks[*cur_cid].align) {
        g_chunks[*cur_cid].align = *pending_align;
        *pending_align = 1u;
    }
    int cid = *cur_cid;
    Sym *s = get_or_add_sym(lbl, -1);
    if (!s->defined) {
        s->chunk_id  = cid;
        s->chunk_off = (uint32_t)g_chunks[cid].buf.len;
        s->sec       = cur_sec;
        s->defined   = true;
        if (cur_sec == SEC_CODE) s->is_func = true;
    } else if (s->is_weak) {
        s->chunk_id  = cid;
        s->chunk_off = (uint32_t)g_chunks[cid].buf.len;
        s->sec       = cur_sec;
        s->is_weak   = false;
        if (cur_sec == SEC_CODE) s->is_func = true;
    }
}

static bool assemble_file(const char *path, int file_id) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "i8051_as: cannot open '%s'\n", path);
        return false;
    }

    SecKind cur_sec = SEC_CODE;
    int cur_cid = -1;
    size_t pending_align = 1u;
    char line_buf[4096];
    int line_no = 0;

    while (fgets(line_buf, (int)sizeof(line_buf), fp)) {
        line_no++;
        strip_comment(line_buf);
        const char *p = line_buf;
        skip_ws(&p);
        if (!*p || *p == '#') continue;

        /* Handle labels (possibly multiple per line) */
        for (;;) {
            skip_ws(&p);
            if (!*p) break;
            const char *q = p;
            char lbl[256];
            if (*q == '"') {
                parse_ident(&q, lbl, sizeof(lbl));
                if (*q == ':') {
                    q++;
                    define_label(lbl, cur_sec, &cur_cid, &pending_align, file_id);
                    p = q;
                    continue;
                }
            } else {
                const char *colon = NULL;
                bool in_q = false;
                for (const char *c = q; *c; ++c) {
                    if (*c == '"') in_q = !in_q;
                    if (in_q) continue;
                    if (*c == ':') { colon = c; break; }
                    if (*c == ' ' || *c == '\t' || *c == ',') break;
                }
                if (colon) {
                    size_t nl = (size_t)(colon - q);
                    if (nl >= sizeof(lbl)) nl = sizeof(lbl) - 1u;
                    memcpy(lbl, q, nl);
                    lbl[nl] = '\0';
                    p = colon + 1;
                    define_label(lbl, cur_sec, &cur_cid, &pending_align, file_id);
                    continue;
                }
            }
            break;
        }

        skip_ws(&p);
        if (!*p) continue;

        char mn[64];
        size_t mlen = 0u;
        while (*p && *p != ' ' && *p != '\t') {
            if (mlen + 1u < sizeof(mn)) mn[mlen++] = *p;
            p++;
        }
        mn[mlen] = '\0';
        skip_ws(&p);

        if (mn[0] == '.') {
            if (ieq(mn, ".text"))   { cur_sec = SEC_CODE;   cur_cid = -1; pending_align = 1u; continue; }
            if (ieq(mn, ".data"))   { cur_sec = SEC_DATA;   cur_cid = -1; pending_align = 1u; continue; }
            if (ieq(mn, ".rodata")) { cur_sec = SEC_RODATA; cur_cid = -1; pending_align = 1u; continue; }
            if (ieq(mn, ".bss"))    { cur_sec = SEC_BSS;    cur_cid = -1; pending_align = 1u; continue; }
            if (ieq(mn, ".section")) {
                char sname[128];
                parse_ident(&p, sname, sizeof(sname));
                cur_cid = -1;
                pending_align = 1u;
                if (strncmp(sname, ".text", 5u) == 0) cur_sec = SEC_CODE;
                else if (strncmp(sname, ".rodata", 7u) == 0 || strncmp(sname, ".data.rel.ro", 12u) == 0) cur_sec = SEC_RODATA;
                else if (strncmp(sname, ".bss", 4u) == 0 || strncmp(sname, ".tbss", 5u) == 0) cur_sec = SEC_BSS;
                else if (strncmp(sname, ".data", 5u) == 0 || strncmp(sname, ".tdata", 6u) == 0) cur_sec = SEC_DATA;
                else cur_sec = SEC_IGNORE;
                continue;
            }
            if (ieq(mn, ".globl") || ieq(mn, ".global")) {
                char sname[256];
                if (parse_ident(&p, sname, sizeof(sname))) {
                    Sym *s = get_or_add_sym(sname, -1);
                    s->is_global = true;
                }
                continue;
            }
            if (ieq(mn, ".set") || ieq(mn, ".equ")) {
                char ops[4][256];
                int nops = split_operands(p, ops);
                if (nops >= 2) {
                    char aname[256], tname[256];
                    const char *ap = ops[0], *tp = ops[1];
                    if (parse_ident(&ap, aname, sizeof(aname)) &&
                        parse_ident(&tp, tname, sizeof(tname))) {
                        Sym *s = get_or_add_sym(aname, -1);
                        s->alias_of = xstrdup(tname);
                    }
                }
                continue;
            }
            if (ieq(mn, ".weak")) {
                char sname[256];
                if (parse_ident(&p, sname, sizeof(sname))) {
                    Sym *s = get_or_add_sym(sname, -1);
                    if (!s->defined) s->is_weak = true;
                }
                continue;
            }
            if (ieq(mn, ".comm") || ieq(mn, ".lcomm")) {
                char ops[4][256];
                int nops = split_operands(p, ops);
                if (nops >= 2) {
                    int64_t sz = 0, al = 1;
                    parse_int_literal(ops[1], &sz);
                    if (nops >= 3) parse_int_literal(ops[2], &al);
                    char sname[256];
                    const char *sp = ops[0];
                    parse_ident(&sp, sname, sizeof(sname));
                    int cid = new_chunk(SEC_BSS, (al > 1) ? (size_t)al : 1u, file_id);
                    for (int64_t k = 0; k < sz; ++k) sec_u8(&g_chunks[cid].buf, 0u);
                    int fid = ieq(mn, ".lcomm") ? file_id : -1;
                    Sym *s = get_or_add_sym(sname, fid);
                    if (!s->defined || s->is_weak) {
                        s->chunk_id  = cid;
                        s->chunk_off = 0u;
                        s->sec       = SEC_BSS;
                        s->defined   = true;
                        s->is_weak   = false;
                    }
                }
                continue;
            }
            if (ieq(mn, ".type") || ieq(mn, ".size") || ieq(mn, ".file") ||
                ieq(mn, ".loc") || ieq(mn, ".ident") || ieq(mn, ".local") ||
                ieq(mn, ".hidden") || ieq(mn, ".protected") || ieq(mn, ".internal") ||
                strncmp(mn, ".cfi_", 5u) == 0) {
                continue;
            }
            if (cur_sec == SEC_IGNORE) continue;

            if (ieq(mn, ".p2align") || ieq(mn, ".balign") || ieq(mn, ".align")) {
                int64_t v = 0;
                char ops[4][256];
                int nops = split_operands(p, ops);
                if (nops >= 1 && parse_int_literal(ops[0], &v) && v > 0) {
                    size_t al = ieq(mn, ".balign") ? (size_t)v : ((size_t)1u << (unsigned)v);
                    if (cur_sec != SEC_CODE) {
                        if (cur_cid >= 0 && g_chunks[cur_cid].sec == cur_sec && g_chunks[cur_cid].buf.len > 0u) {
                            sec_align(&g_chunks[cur_cid].buf, al, 0u);
                        } else if (al > pending_align) {
                            pending_align = al;
                        }
                    }
                }
                continue;
            }
            int cid = ensure_active_chunk(cur_sec, &cur_cid, &pending_align, file_id);
            SecBuf *sb = &g_chunks[cid].buf;
            if (ieq(mn, ".zero") || ieq(mn, ".space") || ieq(mn, ".skip")) {
                char ops[4][256];
                int nops = split_operands(p, ops);
                int64_t cnt = 0, fill = 0;
                if (nops >= 1) parse_int_literal(ops[0], &cnt);
                if (nops >= 2) parse_int_literal(ops[1], &fill);
                for (int64_t k = 0; k < cnt; ++k) sec_u8(sb, (uint8_t)(fill & 0xFF));
                continue;
            }
            if (ieq(mn, ".ascii")) { emit_cstr_bytes(sb, p, false, line_no); continue; }
            if (ieq(mn, ".asciz") || ieq(mn, ".string")) { emit_cstr_bytes(sb, p, true, line_no); continue; }
            if (ieq(mn, ".byte") || ieq(mn, ".short") || ieq(mn, ".word") || ieq(mn, ".2byte") ||
                ieq(mn, ".hword") || ieq(mn, ".long") || ieq(mn, ".4byte") || ieq(mn, ".int") ||
                ieq(mn, ".quad") || ieq(mn, ".8byte")) {
                int width = ieq(mn, ".byte") ? 1
                          : (ieq(mn, ".short") || ieq(mn, ".word") || ieq(mn, ".2byte") || ieq(mn, ".hword")) ? 2
                          : (ieq(mn, ".quad") || ieq(mn, ".8byte")) ? 8 : 4;
                const char *q = p;
                while (*q) {
                    skip_ws(&q);
                    if (!*q) break;
                    char item[256];
                    size_t in = 0u;
                    bool in_q = false;
                    while (*q && (in_q || *q != ',')) {
                        if (*q == '"') in_q = !in_q;
                        if (in + 1u < sizeof(item)) item[in++] = *q;
                        q++;
                    }
                    if (*q == ',') q++;
                    item[in] = '\0';
                    Expr ex;
                    if (!parse_expr(item, &ex)) {
                        fprintf(stderr, "i8051_as: %s:%d: bad data expr '%s'\n", path, line_no, item);
                        fclose(fp);
                        return false;
                    }
                    uint32_t off = (uint32_t)sb->len;
                    if (width == 1) {
                        sec_u8(sb, (uint8_t)(ex.addend & 0xFF));
                        if (ex.has_sym) add_fixup(FIX_LO8, cid, off, off + 1u, ex.sym,
                                                  ex.has_sub_sym ? ex.sub_sym : NULL, file_id, ex.addend, line_no);
                    } else if (width == 2) {
                        sec_u16_le(sb, (uint16_t)(ex.addend & 0xFFFF));
                        if (ex.has_sym) add_fixup(FIX_ABS16_LE, cid, off, off + 2u, ex.sym,
                                                  ex.has_sub_sym ? ex.sub_sym : NULL, file_id, ex.addend, line_no);
                    } else if (width == 4) {
                        sec_u32_le(sb, (uint32_t)(ex.addend & 0xFFFFFFFFu));
                        if (ex.has_sym) add_fixup(FIX_ABS32_LE, cid, off, off + 4u, ex.sym,
                                                  ex.has_sub_sym ? ex.sub_sym : NULL, file_id, ex.addend, line_no);
                    } else {
                        sec_u32_le(sb, (uint32_t)(ex.addend & 0xFFFFFFFFu));
                        sec_u32_le(sb, (uint32_t)(((uint64_t)ex.addend >> 32u) & 0xFFFFFFFFu));
                        if (ex.has_sym) add_fixup(FIX_ABS32_LE, cid, off, off + 4u, ex.sym,
                                                  ex.has_sub_sym ? ex.sub_sym : NULL, file_id, ex.addend, line_no);
                    }
                }
                continue;
            }
            fprintf(stderr, "i8051_as: %s:%d: unknown directive '%s'\n", path, line_no, mn);
            fclose(fp);
            return false;
        }

        if (cur_sec == SEC_IGNORE) continue;
        int cid = ensure_active_chunk(cur_sec, &cur_cid, &pending_align, file_id);
        SecBuf *sb = &g_chunks[cid].buf;
        char ops[4][256];
        int nops = split_operands(p, ops);

        if (ieq(mn, "NOP"))      { sec_u8(sb, 0x00u); continue; }
        if (ieq(mn, "RET"))      { sec_u8(sb, 0x22u); continue; }
        if (ieq(mn, "RETI"))     { sec_u8(sb, 0x32u); continue; }
        if (ieq(mn, "RR"))       { sec_u8(sb, 0x03u); continue; }
        if (ieq(mn, "RRC"))      { sec_u8(sb, 0x13u); continue; }
        if (ieq(mn, "RL"))       { sec_u8(sb, 0x23u); continue; }
        if (ieq(mn, "RLC"))      { sec_u8(sb, 0x33u); continue; }
        if (ieq(mn, "SWAP"))     { sec_u8(sb, 0xC4u); continue; }
        if (ieq(mn, "DA"))       { sec_u8(sb, 0xD4u); continue; }
        if (ieq(mn, "MUL"))      { sec_u8(sb, 0xA4u); continue; }
        if (ieq(mn, "DIV"))      { sec_u8(sb, 0x84u); continue; }

        if (ieq(mn, "LJMP")) { sec_u8(sb, 0x02u); emit_abs16_be_target(cid, ops[0], file_id, line_no); continue; }
        if (ieq(mn, "LCALL")){ sec_u8(sb, 0x12u); emit_abs16_be_target(cid, ops[0], file_id, line_no); continue; }
        if (ieq(mn, "SJMP")) { sec_u8(sb, 0x80u); emit_rel8_target(cid, ops[0], file_id, line_no); continue; }
        if (ieq(mn, "JMP"))  { sec_u8(sb, 0x73u); continue; }
        if (ieq(mn, "JZ"))   { sec_u8(sb, 0x60u); emit_rel8_target(cid, ops[0], file_id, line_no); continue; }
        if (ieq(mn, "JNZ"))  { sec_u8(sb, 0x70u); emit_rel8_target(cid, ops[0], file_id, line_no); continue; }
        if (ieq(mn, "JC"))   { sec_u8(sb, 0x40u); emit_rel8_target(cid, ops[0], file_id, line_no); continue; }
        if (ieq(mn, "JNC"))  { sec_u8(sb, 0x50u); emit_rel8_target(cid, ops[0], file_id, line_no); continue; }

        if (ieq(mn, "JB") || ieq(mn, "JNB") || ieq(mn, "JBC")) {
            uint8_t bit = 0u; bool neg = false;
            if (nops < 2 || !parse_bit(ops[0], &bit, &neg) || neg) {
                fprintf(stderr, "i8051_as: %s:%d: bad bit operand '%s'\n", path, line_no, ops[0]);
                fclose(fp); return false;
            }
            sec_u8(sb, ieq(mn, "JB") ? 0x20u : ieq(mn, "JNB") ? 0x30u : 0x10u);
            sec_u8(sb, bit);
            emit_rel8_target(cid, ops[1], file_id, line_no);
            continue;
        }

        if (ieq(mn, "PUSH") || ieq(mn, "POP")) {
            uint8_t dir = 0u;
            if (nops < 1 || !parse_direct(ops[0], &dir)) {
                fprintf(stderr, "i8051_as: %s:%d: bad PUSH/POP operand '%s'\n", path, line_no, ops[0]);
                fclose(fp); return false;
            }
            sec_u8(sb, ieq(mn, "PUSH") ? 0xC0u : 0xD0u);
            sec_u8(sb, dir);
            continue;
        }

        if (ieq(mn, "INC")) {
            int rn = parse_rn(ops[0]), ri = parse_at_ri(ops[0]);
            uint8_t dir = 0u;
            if (ieq(ops[0], "A"))          sec_u8(sb, 0x04u);
            else if (ieq(ops[0], "DPTR"))  sec_u8(sb, 0xA3u);
            else if (rn >= 0)              sec_u8(sb, (uint8_t)(0x08u + (uint8_t)rn));
            else if (ri >= 0)              sec_u8(sb, (uint8_t)(0x06u + (uint8_t)ri));
            else if (parse_direct(ops[0], &dir)) { sec_u8(sb, 0x05u); sec_u8(sb, dir); }
            else { fprintf(stderr, "i8051_as: %s:%d: bad INC '%s'\n", path, line_no, ops[0]); fclose(fp); return false; }
            continue;
        }

        if (ieq(mn, "DEC")) {
            int rn = parse_rn(ops[0]), ri = parse_at_ri(ops[0]);
            uint8_t dir = 0u;
            if (ieq(ops[0], "A"))          sec_u8(sb, 0x14u);
            else if (rn >= 0)              sec_u8(sb, (uint8_t)(0x18u + (uint8_t)rn));
            else if (ri >= 0)              sec_u8(sb, (uint8_t)(0x16u + (uint8_t)ri));
            else if (parse_direct(ops[0], &dir)) { sec_u8(sb, 0x15u); sec_u8(sb, dir); }
            else { fprintf(stderr, "i8051_as: %s:%d: bad DEC '%s'\n", path, line_no, ops[0]); fclose(fp); return false; }
            continue;
        }

        if (ieq(mn, "CLR") || ieq(mn, "SETB") || ieq(mn, "CPL")) {
            uint8_t bit = 0u; bool neg = false;
            if (ieq(ops[0], "A")) {
                sec_u8(sb, ieq(mn, "CLR") ? 0xE4u : 0xF4u);
            } else if (ieq(ops[0], "C") || ieq(ops[0], "CY")) {
                sec_u8(sb, ieq(mn, "CLR") ? 0xC3u : ieq(mn, "SETB") ? 0xD3u : 0xB3u);
            } else if (parse_bit(ops[0], &bit, &neg) && !neg) {
                sec_u8(sb, ieq(mn, "CLR") ? 0xC2u : ieq(mn, "SETB") ? 0xD2u : 0xB2u);
                sec_u8(sb, bit);
            } else {
                fprintf(stderr, "i8051_as: %s:%d: bad %s '%s'\n", path, line_no, mn, ops[0]);
                fclose(fp); return false;
            }
            continue;
        }

        if (ieq(mn, "ADD"))  { assemble_alu_a(cid, 0x24u, ops[1], file_id, line_no); continue; }
        if (ieq(mn, "ADDC")) { assemble_alu_a(cid, 0x34u, ops[1], file_id, line_no); continue; }
        if (ieq(mn, "SUBB")) { assemble_alu_a(cid, 0x94u, ops[1], file_id, line_no); continue; }

        if (ieq(mn, "ANL") || ieq(mn, "ORL") || ieq(mn, "XRL")) {
            uint8_t dir = 0u, bit = 0u; bool neg = false;
            ImmOp imm;
            if (ieq(ops[0], "A")) {
                uint8_t base = ieq(mn, "ORL") ? 0x44u : ieq(mn, "ANL") ? 0x54u : 0x64u;
                assemble_alu_a(cid, base, ops[1], file_id, line_no);
            } else if ((ieq(ops[0], "C") || ieq(ops[0], "CY")) && !ieq(mn, "XRL")) {
                if (!parse_bit(ops[1], &bit, &neg)) {
                    fprintf(stderr, "i8051_as: %s:%d: bad bit '%s'\n", path, line_no, ops[1]);
                    fclose(fp); return false;
                }
                sec_u8(sb, ieq(mn, "ORL") ? (neg ? 0xA0u : 0x72u) : (neg ? 0xB0u : 0x82u));
                sec_u8(sb, bit);
            } else if (parse_direct(ops[0], &dir)) {
                if (ieq(ops[1], "A")) {
                    sec_u8(sb, ieq(mn, "ORL") ? 0x42u : ieq(mn, "ANL") ? 0x52u : 0x62u);
                    sec_u8(sb, dir);
                } else if (parse_imm_op(ops[1], &imm)) {
                    sec_u8(sb, ieq(mn, "ORL") ? 0x43u : ieq(mn, "ANL") ? 0x53u : 0x63u);
                    sec_u8(sb, dir);
                    emit_imm8(cid, &imm, file_id, line_no);
                } else {
                    fprintf(stderr, "i8051_as: %s:%d: bad %s src '%s'\n", path, line_no, mn, ops[1]);
                    fclose(fp); return false;
                }
            } else {
                fprintf(stderr, "i8051_as: %s:%d: bad %s dst '%s'\n", path, line_no, mn, ops[0]);
                fclose(fp); return false;
            }
            continue;
        }

        if (ieq(mn, "DJNZ")) {
            int rn = parse_rn(ops[0]);
            uint8_t dir = 0u;
            if (rn >= 0) {
                sec_u8(sb, (uint8_t)(0xD8u + (uint8_t)rn));
                emit_rel8_target(cid, ops[1], file_id, line_no);
            } else if (parse_direct(ops[0], &dir)) {
                sec_u8(sb, 0xD5u);
                sec_u8(sb, dir);
                emit_rel8_target(cid, ops[1], file_id, line_no);
            } else {
                fprintf(stderr, "i8051_as: %s:%d: bad DJNZ '%s'\n", path, line_no, ops[0]);
                fclose(fp); return false;
            }
            continue;
        }

        if (ieq(mn, "CJNE")) {
            ImmOp imm;
            uint8_t dir = 0u;
            int rn = parse_rn(ops[0]), ri = parse_at_ri(ops[0]);
            if (ieq(ops[0], "A")) {
                if (parse_imm_op(ops[1], &imm)) {
                    sec_u8(sb, 0xB4u);
                    emit_imm8(cid, &imm, file_id, line_no);
                } else if (parse_direct(ops[1], &dir)) {
                    sec_u8(sb, 0xB5u);
                    sec_u8(sb, dir);
                } else {
                    fprintf(stderr, "i8051_as: %s:%d: bad CJNE A, '%s'\n", path, line_no, ops[1]);
                    fclose(fp); return false;
                }
                emit_rel8_target(cid, ops[2], file_id, line_no);
            } else if (rn >= 0 && parse_imm_op(ops[1], &imm)) {
                sec_u8(sb, (uint8_t)(0xB8u + (uint8_t)rn));
                emit_imm8(cid, &imm, file_id, line_no);
                emit_rel8_target(cid, ops[2], file_id, line_no);
            } else if (ri >= 0 && parse_imm_op(ops[1], &imm)) {
                sec_u8(sb, (uint8_t)(0xB6u + (uint8_t)ri));
                emit_imm8(cid, &imm, file_id, line_no);
                emit_rel8_target(cid, ops[2], file_id, line_no);
            } else {
                fprintf(stderr, "i8051_as: %s:%d: bad CJNE\n", path, line_no);
                fclose(fp); return false;
            }
            continue;
        }

        if (ieq(mn, "XCH")) {
            int rn = parse_rn(ops[1]), ri = parse_at_ri(ops[1]);
            uint8_t dir = 0u;
            if (rn >= 0)                         sec_u8(sb, (uint8_t)(0xC8u + (uint8_t)rn));
            else if (ri >= 0)                    sec_u8(sb, (uint8_t)(0xC6u + (uint8_t)ri));
            else if (parse_direct(ops[1], &dir)) { sec_u8(sb, 0xC5u); sec_u8(sb, dir); }
            else { fprintf(stderr, "i8051_as: %s:%d: bad XCH\n", path, line_no); fclose(fp); return false; }
            continue;
        }

        if (ieq(mn, "MOVX")) {
            if (ieq(ops[0], "A")) {
                int ri = parse_at_ri(ops[1]);
                if (ieq(ops[1], "@DPTR")) sec_u8(sb, 0xE0u);
                else if (ri >= 0)         sec_u8(sb, (uint8_t)(0xE2u + (uint8_t)ri));
                else { fprintf(stderr, "i8051_as: %s:%d: bad MOVX\n", path, line_no); fclose(fp); return false; }
            } else if (ieq(ops[1], "A")) {
                int ri = parse_at_ri(ops[0]);
                if (ieq(ops[0], "@DPTR")) sec_u8(sb, 0xF0u);
                else if (ri >= 0)         sec_u8(sb, (uint8_t)(0xF2u + (uint8_t)ri));
                else { fprintf(stderr, "i8051_as: %s:%d: bad MOVX\n", path, line_no); fclose(fp); return false; }
            } else {
                fprintf(stderr, "i8051_as: %s:%d: bad MOVX\n", path, line_no); fclose(fp); return false;
            }
            continue;
        }

        if (ieq(mn, "MOVC")) {
            if (ieq(ops[1], "@A+DPTR"))     sec_u8(sb, 0x93u);
            else if (ieq(ops[1], "@A+PC"))  sec_u8(sb, 0x83u);
            else { fprintf(stderr, "i8051_as: %s:%d: bad MOVC\n", path, line_no); fclose(fp); return false; }
            continue;
        }

        if (ieq(mn, "MOV")) {
            ImmOp imm;
            uint8_t d0 = 0u, d1 = 0u, bit = 0u;
            bool neg = false;
            int rn0 = parse_rn(ops[0]), ri0 = parse_at_ri(ops[0]);
            int rn1 = parse_rn(ops[1]), ri1 = parse_at_ri(ops[1]);

            if (ieq(ops[0], "DPTR")) {
                if (ops[1][0] != '#') {
                    fprintf(stderr, "i8051_as: %s:%d: MOV DPTR needs #imm16\n", path, line_no);
                    fclose(fp); return false;
                }
                sec_u8(sb, 0x90u);
                emit_abs16_be_target(cid, ops[1] + 1, file_id, line_no);
            } else if (ieq(ops[0], "C") || ieq(ops[0], "CY")) {
                if (!parse_bit(ops[1], &bit, &neg) || neg) {
                    fprintf(stderr, "i8051_as: %s:%d: bad MOV C, bit\n", path, line_no);
                    fclose(fp); return false;
                }
                sec_u8(sb, 0xA2u); sec_u8(sb, bit);
            } else if (ieq(ops[1], "C") || ieq(ops[1], "CY")) {
                if (!parse_bit(ops[0], &bit, &neg) || neg) {
                    fprintf(stderr, "i8051_as: %s:%d: bad MOV bit, C\n", path, line_no);
                    fclose(fp); return false;
                }
                sec_u8(sb, 0x92u); sec_u8(sb, bit);
            } else if (ieq(ops[0], "A")) {
                if (parse_imm_op(ops[1], &imm)) { sec_u8(sb, 0x74u); emit_imm8(cid, &imm, file_id, line_no); }
                else if (rn1 >= 0)              { sec_u8(sb, (uint8_t)(0xE8u + (uint8_t)rn1)); }
                else if (ri1 >= 0)              { sec_u8(sb, (uint8_t)(0xE6u + (uint8_t)ri1)); }
                else if (parse_direct(ops[1], &d1)) { sec_u8(sb, 0xE5u); sec_u8(sb, d1); }
                else { fprintf(stderr, "i8051_as: %s:%d: bad MOV A, '%s'\n", path, line_no, ops[1]); fclose(fp); return false; }
            } else if (rn0 >= 0) {
                if (ieq(ops[1], "A"))           { sec_u8(sb, (uint8_t)(0xF8u + (uint8_t)rn0)); }
                else if (parse_imm_op(ops[1], &imm)) { sec_u8(sb, (uint8_t)(0x78u + (uint8_t)rn0)); emit_imm8(cid, &imm, file_id, line_no); }
                else if (parse_direct(ops[1], &d1))  { sec_u8(sb, (uint8_t)(0xA8u + (uint8_t)rn0)); sec_u8(sb, d1); }
                else { fprintf(stderr, "i8051_as: %s:%d: bad MOV Rn, '%s'\n", path, line_no, ops[1]); fclose(fp); return false; }
            } else if (ri0 >= 0) {
                if (ieq(ops[1], "A"))           { sec_u8(sb, (uint8_t)(0xF6u + (uint8_t)ri0)); }
                else if (parse_imm_op(ops[1], &imm)) { sec_u8(sb, (uint8_t)(0x76u + (uint8_t)ri0)); emit_imm8(cid, &imm, file_id, line_no); }
                else if (parse_direct(ops[1], &d1))  { sec_u8(sb, (uint8_t)(0xA6u + (uint8_t)ri0)); sec_u8(sb, d1); }
                else { fprintf(stderr, "i8051_as: %s:%d: bad MOV @Ri, '%s'\n", path, line_no, ops[1]); fclose(fp); return false; }
            } else if (parse_direct(ops[0], &d0)) {
                if (ieq(ops[1], "A"))           { sec_u8(sb, 0xF5u); sec_u8(sb, d0); }
                else if (rn1 >= 0)              { sec_u8(sb, (uint8_t)(0x88u + (uint8_t)rn1)); sec_u8(sb, d0); }
                else if (ri1 >= 0)              { sec_u8(sb, (uint8_t)(0x86u + (uint8_t)ri1)); sec_u8(sb, d0); }
                else if (parse_imm_op(ops[1], &imm)) { sec_u8(sb, 0x75u); sec_u8(sb, d0); emit_imm8(cid, &imm, file_id, line_no); }
                else if (parse_direct(ops[1], &d1))  { sec_u8(sb, 0x85u); sec_u8(sb, d1); sec_u8(sb, d0); }
                else { fprintf(stderr, "i8051_as: %s:%d: bad MOV dir, '%s'\n", path, line_no, ops[1]); fclose(fp); return false; }
            } else {
                fprintf(stderr, "i8051_as: %s:%d: bad MOV dst '%s'\n", path, line_no, ops[0]);
                fclose(fp); return false;
            }
            continue;
        }

        fprintf(stderr, "i8051_as: %s:%d: unknown instruction '%s'\n", path, line_no, mn);
        fclose(fp);
        return false;
    }

    fclose(fp);
    return true;
}

/* =========================================================================
 * Pass 2: Garbage-Collecting Linker & Relocation Resolver
 * ========================================================================= */

static Sym *lookup_sym(const char *name, int file_id) {
    const char *cur = name;
    for (int hop = 0; hop < 16; ++hop) {
        Sym *s = find_sym(cur, file_id);
        if (!s || (!s->defined && !s->alias_of)) s = find_sym(cur, -1);
        if (!s) return NULL;
        if (s->defined) return s;
        if (s->alias_of) { cur = s->alias_of; continue; }
        return NULL;
    }
    return NULL;
}

static bool resolve_sym_addr(const char *name, int file_id, uint32_t *out_addr) {
    Sym *s = lookup_sym(name, file_id);
    if (!s || s->chunk_id < 0 || !g_chunks[s->chunk_id].live) return false;
    *out_addr = g_secs[s->sec].base + g_chunks[s->chunk_id].out_off + s->chunk_off;
    return true;
}

static bool resolve_num_label(int file_id, int num, int dir, int chunk_id, uint32_t src_off, uint32_t *out_addr) {
    if (dir > 0) {
        for (size_t i = 0u; i < g_nnlabels; ++i) {
            const NumLabel *nl = &g_nlabels[i];
            if (nl->file_id == file_id && nl->num == num && nl->chunk_id == chunk_id && nl->chunk_off > src_off) {
                *out_addr = g_secs[g_chunks[chunk_id].sec].base + g_chunks[chunk_id].out_off + nl->chunk_off;
                return true;
            }
        }
    } else {
        for (size_t i = g_nnlabels; i-- > 0u; ) {
            const NumLabel *nl = &g_nlabels[i];
            if (nl->file_id == file_id && nl->num == num && nl->chunk_id == chunk_id && nl->chunk_off <= src_off) {
                *out_addr = g_secs[g_chunks[chunk_id].sec].base + g_chunks[chunk_id].out_off + nl->chunk_off;
                return true;
            }
        }
    }
    return false;
}

static bool link_image(uint8_t code[65536], uint8_t xdata[65536]) {
    /* 1. Mark reachable chunks starting from reset vector chunk 0 (LJMP _start). */
    int *queue = (int *)malloc((size_t)(g_nchunks + 1) * sizeof(int));
    if (!queue) abort();
    int qh = 0, qt = 0;
    if (g_nchunks > 0) {
        g_chunks[0].live = true;
        queue[qt++] = 0;
    }
    while (qh < qt) {
        int cid = queue[qh++];
        for (size_t i = 0u; i < g_nfixups; ++i) {
            const Fixup *fx = &g_fixups[i];
            if (fx->chunk_id != cid) continue;
            if (fx->sym) {
                Sym *s = lookup_sym(fx->sym, fx->file_id);
                if (s && s->chunk_id >= 0 && !g_chunks[s->chunk_id].live) {
                    g_chunks[s->chunk_id].live = true;
                    queue[qt++] = s->chunk_id;
                }
            }
            if (fx->sub_sym) {
                Sym *s = lookup_sym(fx->sub_sym, fx->file_id);
                if (s && s->chunk_id >= 0 && !g_chunks[s->chunk_id].live) {
                    g_chunks[s->chunk_id].live = true;
                    queue[qt++] = s->chunk_id;
                }
            }
        }
    }
    free(queue);

    /* 2. Lay out live chunks into each output section. */
    for (int s = 0; s < 4; ++s) {
        g_secs[s].len = 0u;
    }
    for (int cid = 0; cid < g_nchunks; ++cid) {
        Chunk *ck = &g_chunks[cid];
        if (!ck->live) continue;
        SecBuf *dst = &g_secs[ck->sec];
        if (ck->sec != SEC_CODE && ck->align > 1u) {
            sec_align(dst, ck->align, 0u);
        }
        ck->out_off = (uint32_t)dst->len;
        if (ck->buf.len > 0u) {
            sec_ensure(dst, ck->buf.len);
            memcpy(dst->data + dst->len, ck->buf.data, ck->buf.len);
            dst->len += ck->buf.len;
        }
    }

    g_secs[SEC_CODE].base   = 0x0000u;
    g_secs[SEC_RODATA].base = 0x0010u;
    g_secs[SEC_DATA].base   = (uint32_t)((g_secs[SEC_RODATA].base + g_secs[SEC_RODATA].len + 1u) & ~1u);
    g_secs[SEC_BSS].base    = (uint32_t)((g_secs[SEC_DATA].base + g_secs[SEC_DATA].len + 1u) & ~1u);

    if (g_secs[SEC_CODE].len > 65536u) {
        fprintf(stderr, "i8051_ld: CODE ROM overflow (%zu bytes > 65536)\n", g_secs[SEC_CODE].len);
        return false;
    }
    uint32_t xdata_end = g_secs[SEC_BSS].base + (uint32_t)g_secs[SEC_BSS].len;
    if (xdata_end > 0xFC00u) {
        fprintf(stderr, "i8051_ld: XDATA overflow (end=0x%04X > 0xFC00)\n", xdata_end);
        return false;
    }

    /* 3. Resolve relocations for all live chunks. */
    for (size_t i = 0u; i < g_nfixups; ++i) {
        const Fixup *fx = &g_fixups[i];
        if (!g_chunks[fx->chunk_id].live) continue;
        SecKind sec = g_chunks[fx->chunk_id].sec;
        uint32_t off = g_chunks[fx->chunk_id].out_off + fx->chunk_off;
        uint32_t pc_after = g_chunks[fx->chunk_id].out_off + fx->pc_after;
        uint32_t target = 0u;

        if (fx->num_lbl >= 0) {
            if (!resolve_num_label(fx->file_id, fx->num_lbl, fx->num_dir, fx->chunk_id, fx->num_src_off, &target)) {
                fprintf(stderr, "i8051_ld: line %d: unresolved local label %d%c\n",
                        fx->line, fx->num_lbl, (fx->num_dir > 0) ? 'f' : 'b');
                return false;
            }
        } else {
            if (!resolve_sym_addr(fx->sym, fx->file_id, &target)) {
                fprintf(stderr, "i8051_ld: line %d: undefined symbol '%s'\n", fx->line, fx->sym);
                return false;
            }
        }
        int64_t val = (int64_t)target + fx->addend;
        if (fx->sub_sym) {
            uint32_t sub_a = 0u;
            if (!resolve_sym_addr(fx->sub_sym, fx->file_id, &sub_a)) {
                fprintf(stderr, "i8051_ld: line %d: undefined sub-symbol '%s'\n", fx->line, fx->sub_sym);
                return false;
            }
            val -= (int64_t)sub_a;
        }

        uint8_t *dst = &g_secs[sec].data[off];
        switch (fx->kind) {
            case FIX_ABS16_BE:
                dst[0] = (uint8_t)(((uint32_t)val >> 8u) & 0xFFu);
                dst[1] = (uint8_t)((uint32_t)val & 0xFFu);
                break;
            case FIX_ABS16_LE:
                dst[0] = (uint8_t)((uint32_t)val & 0xFFu);
                dst[1] = (uint8_t)(((uint32_t)val >> 8u) & 0xFFu);
                break;
            case FIX_ABS32_LE:
                dst[0] = (uint8_t)((uint32_t)val & 0xFFu);
                dst[1] = (uint8_t)(((uint32_t)val >> 8u) & 0xFFu);
                dst[2] = (uint8_t)(((uint32_t)val >> 16u) & 0xFFu);
                dst[3] = (uint8_t)(((uint32_t)val >> 24u) & 0xFFu);
                break;
            case FIX_LO8:
                dst[0] = (uint8_t)((uint32_t)val & 0xFFu);
                break;
            case FIX_HI8:
                dst[0] = (uint8_t)(((uint32_t)val >> 8u) & 0xFFu);
                break;
            case FIX_REL8: {
                int64_t pc_next = (int64_t)(g_secs[sec].base + pc_after);
                int64_t rel = val - pc_next;
                if (rel < -128 || rel > 127) {
                    fprintf(stderr, "i8051_ld: line %d: branch target '%s' out of rel8 range (%" PRId64 ")\n",
                            fx->line, fx->sym ? fx->sym : "num", rel);
                    return false;
                }
                dst[0] = (uint8_t)(int8_t)rel;
                break;
            }
            case FIX_AJMP11:
                dst[0] = (uint8_t)((uint32_t)val & 0xFFu);
                break;
        }
    }

    memset(code, 0xA5, 65536u);
    memset(xdata, 0, 65536u);
    if (g_secs[SEC_CODE].len)   memcpy(code + g_secs[SEC_CODE].base, g_secs[SEC_CODE].data, g_secs[SEC_CODE].len);
    if (g_secs[SEC_RODATA].len) memcpy(xdata + g_secs[SEC_RODATA].base, g_secs[SEC_RODATA].data, g_secs[SEC_RODATA].len);
    if (g_secs[SEC_DATA].len)   memcpy(xdata + g_secs[SEC_DATA].base, g_secs[SEC_DATA].data, g_secs[SEC_DATA].len);
    return true;
}

/* =========================================================================
 * Exact Intel MCS-51 Machine-Cycle Table (Intel MCS-51 Manual Table 2-1)
 * ========================================================================= */

static const uint8_t MCS51_MC[256] = {
    /* 0x00 */ 1, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x10 */ 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x20 */ 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x30 */ 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x40 */ 2, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x50 */ 2, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x60 */ 2, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x70 */ 2, 2, 2, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x80 */ 2, 2, 2, 2, 4, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    /* 0x90 */ 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0xA0 */ 2, 2, 1, 2, 4, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    /* 0xB0 */ 2, 2, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    /* 0xC0 */ 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0xD0 */ 2, 2, 1, 1, 1, 2, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2,
    /* 0xE0 */ 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0xF0 */ 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1
};

/* =========================================================================
 * Intel 8051 CPU Execution Engine
 * ========================================================================= */

typedef struct {
    uint8_t  code[65536];
    uint8_t  xdata[65536];
    uint8_t  iram[256];
    uint8_t  sfr[128];
    uint16_t pc;
    bool     halted;
    int      exit_code;
} Cpu8051;

#define SFR_SP   0x81u
#define SFR_DPL  0x82u
#define SFR_DPH  0x83u
#define SFR_IE   0xA8u
#define SFR_PSW  0xD0u
#define SFR_ACC  0xE0u
#define SFR_B    0xF0u

#define PSW_CY   0x80u
#define PSW_AC   0x40u
#define PSW_OV   0x04u
#define PSW_P    0x01u

static inline void update_parity(Cpu8051 *c) {
    uint8_t a = c->sfr[SFR_ACC - 0x80u];
    uint8_t p = a ^ (uint8_t)(a >> 4u);
    p ^= (uint8_t)(p >> 2u);
    p ^= (uint8_t)(p >> 1u);
    if (p & 1u) c->sfr[SFR_PSW - 0x80u] |= PSW_P;
    else        c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_P;
}

static inline uint8_t rd_dir(const Cpu8051 *c, uint8_t addr) {
    return (addr < 0x80u) ? c->iram[addr] : c->sfr[addr - 0x80u];
}

static inline void wr_dir(Cpu8051 *c, uint8_t addr, uint8_t v) {
    if (addr < 0x80u) {
        c->iram[addr] = v;
    } else {
        c->sfr[addr - 0x80u] = v;
        if (addr == SFR_ACC) update_parity(c);
    }
}

static inline uint8_t rn_addr(const Cpu8051 *c, uint8_t rn) {
    unsigned bank = ((unsigned)c->sfr[SFR_PSW - 0x80u] >> 3u) & 3u;
    return (uint8_t)((bank << 3u) | ((unsigned)rn & 7u));
}

static inline bool rd_bit(const Cpu8051 *c, uint8_t b) {
    uint8_t byte_addr = (b < 0x80u) ? (uint8_t)(0x20u + (b >> 3u)) : (uint8_t)(b & 0xF8u);
    return ((rd_dir(c, byte_addr) >> (b & 7u)) & 1u) != 0u;
}

static inline void wr_bit(Cpu8051 *c, uint8_t b, bool v) {
    uint8_t byte_addr = (b < 0x80u) ? (uint8_t)(0x20u + (b >> 3u)) : (uint8_t)(b & 0xF8u);
    uint8_t cur = rd_dir(c, byte_addr);
    uint8_t mask = (uint8_t)(1u << (b & 7u));
    if (v) cur |= mask;
    else   cur &= (uint8_t)~mask;
    wr_dir(c, byte_addr, cur);
}

static inline uint16_t get_dptr(const Cpu8051 *c) {
    return (uint16_t)((uint16_t)c->sfr[SFR_DPL - 0x80u] |
                      ((uint16_t)c->sfr[SFR_DPH - 0x80u] << 8u));
}

static inline void set_dptr(Cpu8051 *c, uint16_t v) {
    c->sfr[SFR_DPL - 0x80u] = (uint8_t)(v & 0xFFu);
    c->sfr[SFR_DPH - 0x80u] = (uint8_t)((v >> 8u) & 0xFFu);
}

static inline uint8_t rd_xdata(const Cpu8051 *c, uint16_t addr) {
    return c->xdata[addr];
}

static inline void wr_xdata(Cpu8051 *c, uint16_t addr, uint8_t v) {
    if (addr == 0xFFF0u) {
        fputc((int)v, stdout);
        fflush(stdout);
        return;
    }
    if (addr == 0xFFF1u) {
        fflush(stdout);
        c->exit_code = (int)v;
        c->halted    = true;
        return;
    }
    if (addr == 0xFFF2u) {
        fflush(stdout);
        c->exit_code = 132;
        c->halted    = true;
        return;
    }
    c->xdata[addr] = v;
}

static inline void do_add(Cpu8051 *c, uint8_t val, uint8_t cin) {
    uint8_t a = c->sfr[SFR_ACC - 0x80u];
    uint16_t sum = (uint16_t)a + (uint16_t)val + (uint16_t)cin;
    uint8_t res = (uint8_t)(sum & 0xFFu);
    uint8_t psw = c->sfr[SFR_PSW - 0x80u] & (uint8_t)~(PSW_CY | PSW_AC | PSW_OV);
    if (sum > 0xFFu) psw |= PSW_CY;
    if (((a & 0x0Fu) + (val & 0x0Fu) + cin) > 0x0Fu) psw |= PSW_AC;
    if (((a ^ res) & (val ^ res) & 0x80u) != 0u) psw |= PSW_OV;
    c->sfr[SFR_PSW - 0x80u] = psw;
    c->sfr[SFR_ACC - 0x80u] = res;
    update_parity(c);
}

static inline void do_subb(Cpu8051 *c, uint8_t val) {
    uint8_t a = c->sfr[SFR_ACC - 0x80u];
    uint8_t cy = (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 1u : 0u;
    int diff = (int)a - (int)val - (int)cy;
    uint8_t res = (uint8_t)(diff & 0xFF);
    uint8_t psw = c->sfr[SFR_PSW - 0x80u] & (uint8_t)~(PSW_CY | PSW_AC | PSW_OV);
    if (diff < 0) psw |= PSW_CY;
    if (((int)(a & 0x0Fu) - (int)(val & 0x0Fu) - (int)cy) < 0) psw |= PSW_AC;
    if (((a ^ val) & (a ^ res) & 0x80u) != 0u) psw |= PSW_OV;
    c->sfr[SFR_PSW - 0x80u] = psw;
    c->sfr[SFR_ACC - 0x80u] = res;
    update_parity(c);
}

typedef struct {
    const char *name;
    uint16_t    addr;
    uint64_t    self_mc;
    uint64_t    incl_mc;
    uint64_t    calls;
} FnProf;

static int cmp_fn_prof_addr(const void *a, const void *b) {
    const FnProf *fa = (const FnProf *)a;
    const FnProf *fb = (const FnProf *)b;
    if (fa->addr < fb->addr) return -1;
    if (fa->addr > fb->addr) return 1;
    return 0;
}

static int run_sim(Cpu8051 *c, uint64_t max_steps, bool show_cycles) {
    c->pc = 0x0000u;
    c->sfr[SFR_SP - 0x80u] = 0x07u;
    c->halted = false;
    c->exit_code = 0;

    FnProf *fprofs = NULL;
    size_t  nfprofs = 0u;
    int32_t *pc_to_fn = NULL;
    int32_t  call_stack[256];
    uint64_t call_start_mc[256];
    uint32_t call_depth = 0u;

    if (show_cycles) {
        fprofs = (FnProf *)calloc(g_nsyms + 1u, sizeof(FnProf));
        pc_to_fn = (int32_t *)malloc(65536u * sizeof(int32_t));
        if (!fprofs || !pc_to_fn) abort();
        for (size_t i = 0u; i < g_nsyms; ++i) {
            if (g_syms[i].defined && g_syms[i].sec == SEC_CODE && g_syms[i].is_func &&
                g_syms[i].chunk_id >= 0 && g_chunks[g_syms[i].chunk_id].live) {
                fprofs[nfprofs].name = g_syms[i].name;
                fprofs[nfprofs].addr = (uint16_t)(g_secs[SEC_CODE].base +
                                                  g_chunks[g_syms[i].chunk_id].out_off +
                                                  g_syms[i].chunk_off);
                nfprofs++;
            }
        }
        qsort(fprofs, nfprofs, sizeof(FnProf), cmp_fn_prof_addr);
        for (uint32_t a = 0u; a < 65536u; ++a) pc_to_fn[a] = -1;
        for (size_t i = 0u; i < nfprofs; ++i) {
            uint32_t start = fprofs[i].addr;
            uint32_t end   = (i + 1u < nfprofs) ? fprofs[i + 1u].addr : (uint32_t)g_secs[SEC_CODE].len;
            for (uint32_t a = start; a < end && a < 65536u; ++a) {
                pc_to_fn[a] = (int32_t)i;
            }
        }
    }

    uint64_t total_mc = 0u;
    uint64_t steps = 0u;

    while (!c->halted) {
        if (steps >= max_steps) {
            int32_t fi = pc_to_fn[c->pc];
            fprintf(stderr, "i8051_sim: max steps (%" PRIu64 ") exceeded at PC=0x%04X (%s)\n",
                    max_steps, (unsigned)c->pc, (fi >= 0) ? fprofs[fi].name : "?");
            if (show_cycles) {
                for (size_t i = 0u; i < nfprofs; ++i) {
                    if (fprofs[i].self_mc > 0u) {
                        fprintf(stderr, "  PROF %s self=%" PRIu64 " calls=%" PRIu64 "\n",
                                fprofs[i].name, fprofs[i].self_mc, fprofs[i].calls);
                    }
                }
            }
            free(fprofs);
            free(pc_to_fn);
            return 124;
        }
        steps++;
        uint16_t cur_pc = c->pc;
        uint8_t op = c->code[c->pc++];
        uint8_t mc = MCS51_MC[op];
        total_mc += mc;
        if (show_cycles) {
            int32_t fi = pc_to_fn[cur_pc];
            if (fi >= 0) fprofs[fi].self_mc += mc;
        }

        uint8_t b1, b2, v, a;
        uint16_t addr16;
        int8_t rel;

        switch (op) {
            case 0x00u: break;
            case 0x02u:
                b1 = c->code[c->pc++]; b2 = c->code[c->pc++];
                c->pc = (uint16_t)(((uint16_t)b1 << 8u) | b2);
                break;
            case 0x12u:
                b1 = c->code[c->pc++]; b2 = c->code[c->pc++];
                addr16 = (uint16_t)(((uint16_t)b1 << 8u) | b2);
                c->sfr[SFR_SP - 0x80u]++; c->iram[c->sfr[SFR_SP - 0x80u]] = (uint8_t)(c->pc & 0xFFu);
                c->sfr[SFR_SP - 0x80u]++; c->iram[c->sfr[SFR_SP - 0x80u]] = (uint8_t)((c->pc >> 8u) & 0xFFu);
                if (show_cycles && call_depth < 256u) {
                    int32_t cfi = pc_to_fn[addr16];
                    call_stack[call_depth]    = cfi;
                    call_start_mc[call_depth] = total_mc;
                    call_depth++;
                    if (cfi >= 0) fprofs[cfi].calls++;
                }
                c->pc = addr16;
                break;
            case 0x22u:
            case 0x32u:
                b1 = c->iram[c->sfr[SFR_SP - 0x80u]]; c->sfr[SFR_SP - 0x80u]--;
                b2 = c->iram[c->sfr[SFR_SP - 0x80u]]; c->sfr[SFR_SP - 0x80u]--;
                c->pc = (uint16_t)(((uint16_t)b1 << 8u) | b2);
                if (show_cycles && call_depth > 0u) {
                    call_depth--;
                    int32_t cfi = call_stack[call_depth];
                    if (cfi >= 0) fprofs[cfi].incl_mc += (total_mc - call_start_mc[call_depth]);
                }
                break;
            case 0x03u:
                a = c->sfr[SFR_ACC - 0x80u];
                c->sfr[SFR_ACC - 0x80u] = (uint8_t)((a >> 1u) | (a << 7u));
                update_parity(c);
                break;
            case 0x13u: {
                a = c->sfr[SFR_ACC - 0x80u];
                uint8_t cy = (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 0x80u : 0u;
                if (a & 1u) c->sfr[SFR_PSW - 0x80u] |= PSW_CY;
                else        c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY;
                c->sfr[SFR_ACC - 0x80u] = (uint8_t)((a >> 1u) | cy);
                update_parity(c);
                break;
            }
            case 0x23u:
                a = c->sfr[SFR_ACC - 0x80u];
                c->sfr[SFR_ACC - 0x80u] = (uint8_t)((a << 1u) | (a >> 7u));
                update_parity(c);
                break;
            case 0x33u: {
                a = c->sfr[SFR_ACC - 0x80u];
                uint8_t cy = (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 1u : 0u;
                if (a & 0x80u) c->sfr[SFR_PSW - 0x80u] |= PSW_CY;
                else           c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY;
                c->sfr[SFR_ACC - 0x80u] = (uint8_t)((a << 1u) | cy);
                update_parity(c);
                break;
            }
            case 0x04u: c->sfr[SFR_ACC - 0x80u]++; update_parity(c); break;
            case 0x05u: b1 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) + 1u)); break;
            case 0x06u: case 0x07u: v = c->iram[rn_addr(c, op & 1u)]; c->iram[v]++; break;
            case 0x08u: case 0x09u: case 0x0Au: case 0x0Bu:
            case 0x0Cu: case 0x0Du: case 0x0Eu: case 0x0Fu:
                c->iram[rn_addr(c, op & 7u)]++; break;
            case 0x14u: c->sfr[SFR_ACC - 0x80u]--; update_parity(c); break;
            case 0x15u: b1 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) - 1u)); break;
            case 0x16u: case 0x17u: v = c->iram[rn_addr(c, op & 1u)]; c->iram[v]--; break;
            case 0x18u: case 0x19u: case 0x1Au: case 0x1Bu:
            case 0x1Cu: case 0x1Du: case 0x1Eu: case 0x1Fu:
                c->iram[rn_addr(c, op & 7u)]--; break;
            case 0x10u:
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                if (rd_bit(c, b1)) { wr_bit(c, b1, false); c->pc = (uint16_t)(c->pc + rel); }
                break;
            case 0x20u:
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                if (rd_bit(c, b1)) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0x30u:
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                if (!rd_bit(c, b1)) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0x40u: rel = (int8_t)c->code[c->pc++]; if (c->sfr[SFR_PSW - 0x80u] & PSW_CY) c->pc = (uint16_t)(c->pc + rel); break;
            case 0x50u: rel = (int8_t)c->code[c->pc++]; if (!(c->sfr[SFR_PSW - 0x80u] & PSW_CY)) c->pc = (uint16_t)(c->pc + rel); break;
            case 0x60u: rel = (int8_t)c->code[c->pc++]; if (c->sfr[SFR_ACC - 0x80u] == 0u) c->pc = (uint16_t)(c->pc + rel); break;
            case 0x70u: rel = (int8_t)c->code[c->pc++]; if (c->sfr[SFR_ACC - 0x80u] != 0u) c->pc = (uint16_t)(c->pc + rel); break;
            case 0x80u: rel = (int8_t)c->code[c->pc++]; c->pc = (uint16_t)(c->pc + rel); break;
            case 0x73u:
                c->pc = (uint16_t)(get_dptr(c) + (uint16_t)c->sfr[SFR_ACC - 0x80u]);
                break;
            case 0x24u: do_add(c, c->code[c->pc++], 0u); break;
            case 0x25u: do_add(c, rd_dir(c, c->code[c->pc++]), 0u); break;
            case 0x26u: case 0x27u: do_add(c, c->iram[c->iram[rn_addr(c, op & 1u)]], 0u); break;
            case 0x28u: case 0x29u: case 0x2Au: case 0x2Bu:
            case 0x2Cu: case 0x2Du: case 0x2Eu: case 0x2Fu:
                do_add(c, c->iram[rn_addr(c, op & 7u)], 0u); break;
            case 0x34u: do_add(c, c->code[c->pc++], (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 1u : 0u); break;
            case 0x35u: do_add(c, rd_dir(c, c->code[c->pc++]), (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 1u : 0u); break;
            case 0x36u: case 0x37u: do_add(c, c->iram[c->iram[rn_addr(c, op & 1u)]], (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 1u : 0u); break;
            case 0x38u: case 0x39u: case 0x3Au: case 0x3Bu:
            case 0x3Cu: case 0x3Du: case 0x3Eu: case 0x3Fu:
                do_add(c, c->iram[rn_addr(c, op & 7u)], (c->sfr[SFR_PSW - 0x80u] & PSW_CY) ? 1u : 0u); break;
            case 0x94u: do_subb(c, c->code[c->pc++]); break;
            case 0x95u: do_subb(c, rd_dir(c, c->code[c->pc++])); break;
            case 0x96u: case 0x97u: do_subb(c, c->iram[c->iram[rn_addr(c, op & 1u)]]); break;
            case 0x98u: case 0x99u: case 0x9Au: case 0x9Bu:
            case 0x9Cu: case 0x9Du: case 0x9Eu: case 0x9Fu:
                do_subb(c, c->iram[rn_addr(c, op & 7u)]); break;
            case 0x42u: b1 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) | c->sfr[SFR_ACC - 0x80u])); break;
            case 0x43u: b1 = c->code[c->pc++]; b2 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) | b2)); break;
            case 0x44u: c->sfr[SFR_ACC - 0x80u] |= c->code[c->pc++]; update_parity(c); break;
            case 0x45u: c->sfr[SFR_ACC - 0x80u] |= rd_dir(c, c->code[c->pc++]); update_parity(c); break;
            case 0x46u: case 0x47u: c->sfr[SFR_ACC - 0x80u] |= c->iram[c->iram[rn_addr(c, op & 1u)]]; update_parity(c); break;
            case 0x48u: case 0x49u: case 0x4Au: case 0x4Bu:
            case 0x4Cu: case 0x4Du: case 0x4Eu: case 0x4Fu:
                c->sfr[SFR_ACC - 0x80u] |= c->iram[rn_addr(c, op & 7u)]; update_parity(c); break;
            case 0x52u: b1 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) & c->sfr[SFR_ACC - 0x80u])); break;
            case 0x53u: b1 = c->code[c->pc++]; b2 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) & b2)); break;
            case 0x54u: c->sfr[SFR_ACC - 0x80u] &= c->code[c->pc++]; update_parity(c); break;
            case 0x55u: c->sfr[SFR_ACC - 0x80u] &= rd_dir(c, c->code[c->pc++]); update_parity(c); break;
            case 0x56u: case 0x57u: c->sfr[SFR_ACC - 0x80u] &= c->iram[c->iram[rn_addr(c, op & 1u)]]; update_parity(c); break;
            case 0x58u: case 0x59u: case 0x5Au: case 0x5Bu:
            case 0x5Cu: case 0x5Du: case 0x5Eu: case 0x5Fu:
                c->sfr[SFR_ACC - 0x80u] &= c->iram[rn_addr(c, op & 7u)]; update_parity(c); break;
            case 0x62u: b1 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) ^ c->sfr[SFR_ACC - 0x80u])); break;
            case 0x63u: b1 = c->code[c->pc++]; b2 = c->code[c->pc++]; wr_dir(c, b1, (uint8_t)(rd_dir(c, b1) ^ b2)); break;
            case 0x64u: c->sfr[SFR_ACC - 0x80u] ^= c->code[c->pc++]; update_parity(c); break;
            case 0x65u: c->sfr[SFR_ACC - 0x80u] ^= rd_dir(c, c->code[c->pc++]); update_parity(c); break;
            case 0x66u: case 0x67u: c->sfr[SFR_ACC - 0x80u] ^= c->iram[c->iram[rn_addr(c, op & 1u)]]; update_parity(c); break;
            case 0x68u: case 0x69u: case 0x6Au: case 0x6Bu:
            case 0x6Cu: case 0x6Du: case 0x6Eu: case 0x6Fu:
                c->sfr[SFR_ACC - 0x80u] ^= c->iram[rn_addr(c, op & 7u)]; update_parity(c); break;
            case 0x72u: b1 = c->code[c->pc++]; if (rd_bit(c, b1)) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; break;
            case 0x82u: b1 = c->code[c->pc++]; if (!rd_bit(c, b1)) c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY; break;
            case 0xA0u: b1 = c->code[c->pc++]; if (!rd_bit(c, b1)) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; break;
            case 0xB0u: b1 = c->code[c->pc++]; if (rd_bit(c, b1)) c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY; break;
            case 0xA2u: b1 = c->code[c->pc++]; if (rd_bit(c, b1)) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; else c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY; break;
            case 0x92u: b1 = c->code[c->pc++]; wr_bit(c, b1, (c->sfr[SFR_PSW - 0x80u] & PSW_CY) != 0u); break;
            case 0xB2u: b1 = c->code[c->pc++]; wr_bit(c, b1, !rd_bit(c, b1)); break;
            case 0xB3u: c->sfr[SFR_PSW - 0x80u] ^= PSW_CY; break;
            case 0xC2u: b1 = c->code[c->pc++]; wr_bit(c, b1, false); break;
            case 0xC3u: c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY; break;
            case 0xD2u: b1 = c->code[c->pc++]; wr_bit(c, b1, true); break;
            case 0xD3u: c->sfr[SFR_PSW - 0x80u] |= PSW_CY; break;
            case 0x74u: c->sfr[SFR_ACC - 0x80u] = c->code[c->pc++]; update_parity(c); break;
            case 0x75u: b1 = c->code[c->pc++]; b2 = c->code[c->pc++]; wr_dir(c, b1, b2); break;
            case 0x76u: case 0x77u: b1 = c->code[c->pc++]; c->iram[c->iram[rn_addr(c, op & 1u)]] = b1; break;
            case 0x78u: case 0x79u: case 0x7Au: case 0x7Bu:
            case 0x7Cu: case 0x7Du: case 0x7Eu: case 0x7Fu:
                c->iram[rn_addr(c, op & 7u)] = c->code[c->pc++]; break;
            case 0x85u: b1 = c->code[c->pc++]; b2 = c->code[c->pc++]; wr_dir(c, b2, rd_dir(c, b1)); break;
            case 0x86u: case 0x87u: b1 = c->code[c->pc++]; wr_dir(c, b1, c->iram[c->iram[rn_addr(c, op & 1u)]]); break;
            case 0x88u: case 0x89u: case 0x8Au: case 0x8Bu:
            case 0x8Cu: case 0x8Du: case 0x8Eu: case 0x8Fu:
                b1 = c->code[c->pc++]; wr_dir(c, b1, c->iram[rn_addr(c, op & 7u)]); break;
            case 0x90u:
                b1 = c->code[c->pc++]; b2 = c->code[c->pc++];
                set_dptr(c, (uint16_t)(((uint16_t)b1 << 8u) | b2));
                break;
            case 0xA3u: set_dptr(c, (uint16_t)(get_dptr(c) + 1u)); break;
            case 0xA6u: case 0xA7u: b1 = c->code[c->pc++]; c->iram[c->iram[rn_addr(c, op & 1u)]] = rd_dir(c, b1); break;
            case 0xA8u: case 0xA9u: case 0xAAu: case 0xABu:
            case 0xACu: case 0xADu: case 0xAEu: case 0xAFu:
                b1 = c->code[c->pc++]; c->iram[rn_addr(c, op & 7u)] = rd_dir(c, b1); break;
            case 0xE4u: c->sfr[SFR_ACC - 0x80u] = 0u; update_parity(c); break;
            case 0xF4u: c->sfr[SFR_ACC - 0x80u] = (uint8_t)~c->sfr[SFR_ACC - 0x80u]; update_parity(c); break;
            case 0xE5u: c->sfr[SFR_ACC - 0x80u] = rd_dir(c, c->code[c->pc++]); update_parity(c); break;
            case 0xE6u: case 0xE7u: c->sfr[SFR_ACC - 0x80u] = c->iram[c->iram[rn_addr(c, op & 1u)]]; update_parity(c); break;
            case 0xE8u: case 0xE9u: case 0xEAu: case 0xEBu:
            case 0xECu: case 0xEDu: case 0xEEu: case 0xEFu:
                c->sfr[SFR_ACC - 0x80u] = c->iram[rn_addr(c, op & 7u)]; update_parity(c); break;
            case 0xF5u: wr_dir(c, c->code[c->pc++], c->sfr[SFR_ACC - 0x80u]); break;
            case 0xF6u: case 0xF7u: c->iram[c->iram[rn_addr(c, op & 1u)]] = c->sfr[SFR_ACC - 0x80u]; break;
            case 0xF8u: case 0xF9u: case 0xFAu: case 0xFBu:
            case 0xFCu: case 0xFDu: case 0xFEu: case 0xFFu:
                c->iram[rn_addr(c, op & 7u)] = c->sfr[SFR_ACC - 0x80u]; break;
            case 0xE0u: c->sfr[SFR_ACC - 0x80u] = rd_xdata(c, get_dptr(c)); update_parity(c); break;
            case 0xF0u: wr_xdata(c, get_dptr(c), c->sfr[SFR_ACC - 0x80u]); break;
            case 0xE2u: case 0xE3u: c->sfr[SFR_ACC - 0x80u] = rd_xdata(c, c->iram[rn_addr(c, op & 1u)]); update_parity(c); break;
            case 0xF2u: case 0xF3u: wr_xdata(c, c->iram[rn_addr(c, op & 1u)], c->sfr[SFR_ACC - 0x80u]); break;
            case 0x83u: c->sfr[SFR_ACC - 0x80u] = c->code[(uint16_t)(c->pc + c->sfr[SFR_ACC - 0x80u])]; update_parity(c); break;
            case 0x93u: c->sfr[SFR_ACC - 0x80u] = c->code[(uint16_t)(get_dptr(c) + c->sfr[SFR_ACC - 0x80u])]; update_parity(c); break;
            case 0xC0u: b1 = c->code[c->pc++]; v = rd_dir(c, b1); c->sfr[SFR_SP - 0x80u]++; c->iram[c->sfr[SFR_SP - 0x80u]] = v; break;
            case 0xD0u: b1 = c->code[c->pc++]; v = c->iram[c->sfr[SFR_SP - 0x80u]]; c->sfr[SFR_SP - 0x80u]--; wr_dir(c, b1, v); break;
            case 0xC4u: a = c->sfr[SFR_ACC - 0x80u]; c->sfr[SFR_ACC - 0x80u] = (uint8_t)((a << 4u) | (a >> 4u)); break;
            case 0xC5u: b1 = c->code[c->pc++]; v = rd_dir(c, b1); wr_dir(c, b1, c->sfr[SFR_ACC - 0x80u]); c->sfr[SFR_ACC - 0x80u] = v; update_parity(c); break;
            case 0xC6u: case 0xC7u: b1 = c->iram[rn_addr(c, op & 1u)]; v = c->iram[b1]; c->iram[b1] = c->sfr[SFR_ACC - 0x80u]; c->sfr[SFR_ACC - 0x80u] = v; update_parity(c); break;
            case 0xC8u: case 0xC9u: case 0xCAu: case 0xCBu:
            case 0xCCu: case 0xCDu: case 0xCEu: case 0xCFu:
                b1 = rn_addr(c, op & 7u); v = c->iram[b1]; c->iram[b1] = c->sfr[SFR_ACC - 0x80u]; c->sfr[SFR_ACC - 0x80u] = v; update_parity(c); break;
            case 0xA4u: {
                uint16_t prod = (uint16_t)c->sfr[SFR_ACC - 0x80u] * (uint16_t)c->sfr[SFR_B - 0x80u];
                c->sfr[SFR_ACC - 0x80u] = (uint8_t)(prod & 0xFFu);
                c->sfr[SFR_B - 0x80u]   = (uint8_t)((prod >> 8u) & 0xFFu);
                c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~(PSW_CY | PSW_OV);
                if (c->sfr[SFR_B - 0x80u] != 0u) c->sfr[SFR_PSW - 0x80u] |= PSW_OV;
                update_parity(c);
                break;
            }
            case 0x84u: {
                uint8_t dv = c->sfr[SFR_B - 0x80u];
                c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~(PSW_CY | PSW_OV);
                if (dv == 0u) {
                    c->sfr[SFR_PSW - 0x80u] |= PSW_OV;
                } else {
                    uint8_t num = c->sfr[SFR_ACC - 0x80u];
                    c->sfr[SFR_ACC - 0x80u] = (uint8_t)(num / dv);
                    c->sfr[SFR_B - 0x80u]   = (uint8_t)(num % dv);
                }
                update_parity(c);
                break;
            }
            case 0xB4u:
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                a = c->sfr[SFR_ACC - 0x80u];
                if (a < b1) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; else c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY;
                if (a != b1) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0xB5u:
                b1 = rd_dir(c, c->code[c->pc++]); rel = (int8_t)c->code[c->pc++];
                a = c->sfr[SFR_ACC - 0x80u];
                if (a < b1) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; else c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY;
                if (a != b1) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0xB6u: case 0xB7u:
                v = c->iram[c->iram[rn_addr(c, op & 1u)]];
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                if (v < b1) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; else c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY;
                if (v != b1) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0xB8u: case 0xB9u: case 0xBAu: case 0xBBu:
            case 0xBCu: case 0xBDu: case 0xBEu: case 0xBFu:
                v = c->iram[rn_addr(c, op & 7u)];
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                if (v < b1) c->sfr[SFR_PSW - 0x80u] |= PSW_CY; else c->sfr[SFR_PSW - 0x80u] &= (uint8_t)~PSW_CY;
                if (v != b1) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0xD5u:
                b1 = c->code[c->pc++]; rel = (int8_t)c->code[c->pc++];
                v = (uint8_t)(rd_dir(c, b1) - 1u);
                wr_dir(c, b1, v);
                if (v != 0u) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0xD8u: case 0xD9u: case 0xDAu: case 0xDBu:
            case 0xDCu: case 0xDDu: case 0xDEu: case 0xDFu:
                rel = (int8_t)c->code[c->pc++];
                b1 = rn_addr(c, op & 7u);
                v = (uint8_t)(c->iram[b1] - 1u);
                c->iram[b1] = v;
                if (v != 0u) c->pc = (uint16_t)(c->pc + rel);
                break;
            case 0xA5u:
                fflush(stdout);
                c->exit_code = 132;
                c->halted = true;
                break;
            default:
                if ((op & 0x1Fu) == 0x01u) {
                    b1 = c->code[c->pc++];
                    c->pc = (uint16_t)(((unsigned)c->pc & 0xF800u) | (((unsigned)op & 0xE0u) << 3u) | (unsigned)b1);
                } else if ((op & 0x1Fu) == 0x11u) {
                    b1 = c->code[c->pc++];
                    addr16 = (uint16_t)(((unsigned)c->pc & 0xF800u) | (((unsigned)op & 0xE0u) << 3u) | (unsigned)b1);
                    c->sfr[SFR_SP - 0x80u]++; c->iram[c->sfr[SFR_SP - 0x80u]] = (uint8_t)(c->pc & 0xFFu);
                    c->sfr[SFR_SP - 0x80u]++; c->iram[c->sfr[SFR_SP - 0x80u]] = (uint8_t)((c->pc >> 8u) & 0xFFu);
                    c->pc = addr16;
                } else {
                    fprintf(stderr, "i8051_sim: unsupported opcode 0x%02X at PC=0x%04X\n",
                            (unsigned)op, (unsigned)cur_pc);
                    c->exit_code = 132;
                    c->halted = true;
                }
                break;
        }
    }

    if (show_cycles) {
        fprintf(stderr, "CYCLES=%" PRIu64 "\n", total_mc);
        for (size_t i = 0u; i < nfprofs; ++i) {
            if (fprofs[i].self_mc > 0u || fprofs[i].incl_mc > 0u) {
                uint64_t inc = (fprofs[i].incl_mc >= fprofs[i].self_mc) ? fprofs[i].incl_mc : fprofs[i].self_mc;
                fprintf(stderr, "FUNC %s self=%" PRIu64 " incl=%" PRIu64 " calls=%" PRIu64 "\n",
                        fprofs[i].name, fprofs[i].self_mc, inc, fprofs[i].calls);
            }
        }
    }

    free(fprofs);
    free(pc_to_fn);
    return c->exit_code;
}

static bool emit_ihex_code(const char *path, const uint8_t *code, size_t len) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return false; }
    for (size_t addr = 0u; addr < len; addr += 16u) {
        size_t n = (len - addr < 16u) ? (len - addr) : 16u;
        uint32_t sum = (uint32_t)n + ((uint32_t)(addr >> 8u) & 0xFFu) + ((uint32_t)addr & 0xFFu);
        fprintf(f, ":%02X%04X00", (unsigned)n, (unsigned)addr);
        for (size_t i = 0u; i < n; ++i) {
            uint8_t b = code[addr + i];
            sum += b;
            fprintf(f, "%02X", (unsigned)b);
        }
        fprintf(f, "%02X\n", (unsigned)((0u - sum) & 0xFFu));
    }
    fprintf(f, ":00000001FF\n");
    fclose(f);
    return true;
}

int main(int argc, char **argv) {
    uint64_t max_steps = 50000000ULL;
    bool show_cycles = false;
    bool assemble_only = false;
    const char *emit_ihx = NULL;
    const char *emit_xdata = NULL;
    const char *inputs[64];
    int ninputs = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--cycles") == 0) {
            show_cycles = true;
        } else if (strcmp(argv[i], "--assemble-only") == 0) {
            assemble_only = true;
        } else if (strcmp(argv[i], "--emit-ihx") == 0 && i + 1 < argc) {
            emit_ihx = argv[++i];
        } else if (strcmp(argv[i], "--emit-xdata") == 0 && i + 1 < argc) {
            emit_xdata = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "i8051_as_sim: unknown option '%s'\n", argv[i]);
            return 2;
        } else if (ninputs < 64) {
            inputs[ninputs++] = argv[i];
        }
    }
    if (ninputs == 0) {
        fprintf(stderr, "usage: i8051_as_sim [--max-steps N] [--cycles] [--assemble-only] file1.s ...\n");
        return 2;
    }

    /* Chunk 0: 3-byte reset vector at CODE 0x0000: LJMP _start */
    if (!assemble_only) {
        int rcid = new_chunk(SEC_CODE, 1u, -1);
        sec_u8(&g_chunks[rcid].buf, 0x02u);
        add_fixup(FIX_ABS16_BE, rcid, 1u, 3u, "_start", NULL, -1, 0, 0);
        sec_u8(&g_chunks[rcid].buf, 0u);
        sec_u8(&g_chunks[rcid].buf, 0u);
    }

    for (int i = 0; i < ninputs; ++i) {
        if (!assemble_file(inputs[i], i)) return 1;
    }

    if (assemble_only) {
        for (int cid = 0; cid < g_nchunks; ++cid) g_chunks[cid].live = true;
        for (size_t i = 0u; i < g_nfixups; ++i) {
            const Fixup *fx = &g_fixups[i];
            if (fx->kind == FIX_REL8 && fx->sym) {
                Sym *s = lookup_sym(fx->sym, fx->file_id);
                if (s && s->chunk_id == fx->chunk_id) {
                    int64_t rel = (int64_t)s->chunk_off + fx->addend - (int64_t)fx->pc_after;
                    if (rel < -128 || rel > 127) {
                        fprintf(stderr, "i8051_as: line %d: rel8 overflow %" PRId64 " for '%s'\n",
                                fx->line, rel, fx->sym);
                        return 1;
                    }
                }
            }
        }
        return 0;
    }

    Cpu8051 *cpu = (Cpu8051 *)calloc(1u, sizeof(Cpu8051));
    if (!cpu) abort();
    if (!link_image(cpu->code, cpu->xdata)) {
        free(cpu);
        return 1;
    }
    if (emit_ihx || emit_xdata) {
        int rc = 0;
        if (emit_ihx && !emit_ihex_code(emit_ihx, cpu->code, g_secs[SEC_CODE].len)) rc = 1;
        if (emit_xdata) {
            FILE *xf = fopen(emit_xdata, "wb");
            if (!xf) { perror(emit_xdata); rc = 1; }
            else {
                size_t xlen = (size_t)g_secs[SEC_DATA].base + g_secs[SEC_DATA].len;
                if (xlen < (size_t)g_secs[SEC_RODATA].base + g_secs[SEC_RODATA].len)
                    xlen = (size_t)g_secs[SEC_RODATA].base + g_secs[SEC_RODATA].len;
                if (xlen > 65536u) xlen = 65536u;
                if (xlen > 0u && fwrite(cpu->xdata, 1u, xlen, xf) != xlen) rc = 1;
                fclose(xf);
            }
        }
        free(cpu);
        return rc;
    }
    int rc = run_sim(cpu, max_steps, show_cycles);
    free(cpu);
    return rc;
}
