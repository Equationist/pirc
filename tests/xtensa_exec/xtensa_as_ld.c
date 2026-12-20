/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Self-contained strict-C99 Xtensa Call0 Assembler & Static ELF32 Linker
 * targeting QEMU `qemu-system-xtensa -M sim -cpu dc232b -semihosting`.
 *
 * Usage: xtensa_as_ld -o out.elf input1.s [input2.s ...]
 *
 * Memory Map (QEMU dc232b sim):
 *   PHDR 0: 0xFE000000 (Reset vector stub -> jumps to _start)
 *   PHDR 1: 0xD0000000 (RAM: 0xD00003C0 exception trap vector exiting 132,
 *                       0xD0001000+ .text / .rodata / .data / .bss,
 *                       stack top at 0xD0800000)
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { SEC_TEXT = 0, SEC_RODATA = 1, SEC_DATA = 2, SEC_BSS = 3 } SecKind;

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    uint32_t vaddr;
} SecBuf;

static void sec_ensure(SecBuf *s, size_t extra) {
    if (s->len + extra <= s->cap) return;
    size_t ncap = s->cap ? s->cap * 2u : 4096u;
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

static void sec_u16(SecBuf *s, uint16_t v) {
    sec_ensure(s, 2u);
    s->data[s->len++] = (uint8_t)(v & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void sec_u24(SecBuf *s, uint32_t v) {
    sec_ensure(s, 3u);
    s->data[s->len++] = (uint8_t)(v & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 8u) & 0xFFu);
    s->data[s->len++] = (uint8_t)((v >> 16u) & 0xFFu);
}

static void sec_u32(SecBuf *s, uint32_t v) {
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

static void write_u24_at(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
}

static void write_u32_at(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static uint32_t read_u24_at(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u);
}

typedef struct {
    char    *name;
    int      file_id; /* -1 for global/weak, >= 0 for file-local (.L* or static) */
    SecKind  sec;
    uint32_t off;
    bool     defined;
    bool     is_weak;
    bool     is_global;
} Sym;

typedef enum {
    FIX_ABS32 = 0,
    FIX_REL32_DIFF,
    FIX_L32R,
    FIX_CALL0,
    FIX_J,
    FIX_BCC,
    FIX_BCCZ
} FixKind;

typedef struct {
    FixKind  kind;
    SecKind  sec;
    uint32_t off;
    char    *sym;
    char    *sub_sym;
    int      file_id;
    int64_t  addend;
} Fixup;

typedef struct {
    SecBuf  secs[4];
    Sym    *syms;
    size_t  sym_len, sym_cap;
    Fixup  *fixups;
    size_t  fix_len, fix_cap;
} AsmState;

static char *xstrdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) abort();
    memcpy(p, s, n + 1u);
    return p;
}

static bool is_local_name(const char *name) {
    return name[0] == '.';
}

static Sym *find_sym(AsmState *st, const char *name, int file_id) {
    if (is_local_name(name)) {
        for (size_t i = 0u; i < st->sym_len; ++i) {
            if (st->syms[i].file_id == file_id && strcmp(st->syms[i].name, name) == 0) {
                return &st->syms[i];
            }
        }
        return NULL;
    }
    /* Prefer same-file local (non-global) definition first, then global definition. */
    Sym *glob = NULL;
    for (size_t i = 0u; i < st->sym_len; ++i) {
        if (strcmp(st->syms[i].name, name) == 0) {
            if (st->syms[i].file_id == file_id) return &st->syms[i];
            if (st->syms[i].file_id == -1) glob = &st->syms[i];
        }
    }
    return glob;
}

static Sym *get_or_add_sym(AsmState *st, const char *name, int file_id) {
    int key_fid = is_local_name(name) ? file_id : -1;
    for (size_t i = 0u; i < st->sym_len; ++i) {
        if (st->syms[i].file_id == key_fid && strcmp(st->syms[i].name, name) == 0) {
            return &st->syms[i];
        }
    }
    if (st->sym_len == st->sym_cap) {
        size_t nc = st->sym_cap ? st->sym_cap * 2u : 256u;
        st->syms = (Sym *)realloc(st->syms, nc * sizeof(Sym));
        if (!st->syms) abort();
        st->sym_cap = nc;
    }
    Sym *s = &st->syms[st->sym_len++];
    memset(s, 0, sizeof(*s));
    s->name    = xstrdup(name);
    s->file_id = key_fid;
    return s;
}

static void define_sym(AsmState *st, const char *name, int file_id, SecKind sec, uint32_t off) {
    Sym *s = NULL;
    if (is_local_name(name)) {
        s = get_or_add_sym(st, name, file_id);
        s->sec = sec; s->off = off; s->defined = true;
        return;
    }
    /* Check if marked global/weak in global table, else define as file-local or global. */
    Sym *g = get_or_add_sym(st, name, -1);
    if (!g->defined || g->is_weak) {
        g->sec     = sec;
        g->off     = off;
        g->defined = true;
        if (!g->is_weak) g->is_global = true;
    } else {
        /* Second definition when first was strong: keep as file-local static symbol. */
        if (st->sym_len == st->sym_cap) {
            size_t nc = st->sym_cap ? st->sym_cap * 2u : 256u;
            st->syms = (Sym *)realloc(st->syms, nc * sizeof(Sym));
            if (!st->syms) abort();
            st->sym_cap = nc;
        }
        s = &st->syms[st->sym_len++];
        memset(s, 0, sizeof(*s));
        s->name    = xstrdup(name);
        s->file_id = file_id;
        s->sec     = sec;
        s->off     = off;
        s->defined = true;
    }
}

static void add_fixup(AsmState *st, FixKind kind, SecKind sec, uint32_t off,
                      const char *sym, int file_id, int64_t addend) {
    if (st->fix_len == st->fix_cap) {
        size_t nc = st->fix_cap ? st->fix_cap * 2u : 512u;
        st->fixups = (Fixup *)realloc(st->fixups, nc * sizeof(Fixup));
        if (!st->fixups) abort();
        st->fix_cap = nc;
    }
    Fixup *f = &st->fixups[st->fix_len++];
    f->kind    = kind;
    f->sec     = sec;
    f->off     = off;
    f->sym     = xstrdup(sym);
    f->sub_sym = NULL;
    f->file_id = file_id;
    f->addend  = addend;
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    return p;
}

static void trim_right(char *s) {
    size_t n = strlen(s);
    while (n > 0u && (s[n - 1u] == ' ' || s[n - 1u] == '\t' || s[n - 1u] == '\r' || s[n - 1u] == '\n')) {
        s[--n] = '\0';
    }
}

/* Strip comment starting with '#' outside of double-quoted strings. */
static void strip_comment(char *s) {
    bool in_q = false;
    for (char *p = s; *p; ++p) {
        if (*p == '\\' && in_q && p[1]) { p++; continue; }
        if (*p == '"') { in_q = !in_q; continue; }
        if (*p == '#' && !in_q) { *p = '\0'; break; }
    }
    trim_right(s);
}

static void unquote_ident(const char *src, char *dst, size_t dst_sz) {
    src = skip_ws(src);
    size_t n = 0u;
    if (*src == '"') {
        src++;
        while (*src && *src != '"' && n + 1u < dst_sz) dst[n++] = *src++;
    } else {
        while (*src && !isspace((unsigned char)*src) && *src != ',' && *src != ':' && n + 1u < dst_sz) {
            dst[n++] = *src++;
        }
    }
    dst[n] = '\0';
}

static int parse_reg(const char *tok) {
    tok = skip_ws(tok);
    if (strcmp(tok, "sp") == 0) return 1;
    if ((tok[0] == 'a' || tok[0] == 'A') && isdigit((unsigned char)tok[1])) {
        char *end = NULL;
        long v = strtol(tok + 1, &end, 10);
        if (end && (*end == '\0' || isspace((unsigned char)*end)) && v >= 0 && v <= 15) {
            return (int)v;
        }
    }
    return -1;
}

static bool parse_int64(const char *s, int64_t *out) {
    s = skip_ws(s);
    if (*s == '\0') return false;
    char *end = NULL;
    int64_t v = (int64_t)strtoll(s, &end, 0);
    if (end == s) return false;
    end = (char *)skip_ws(end);
    if (*end != '\0') return false;
    *out = v;
    return true;
}

/* Parse expression: either pure integer or sym[+/-imm] */
static bool parse_expr(const char *s, bool *is_sym, char *sym_out, size_t sym_sz, int64_t *imm_out) {
    s = skip_ws(s);
    int64_t iv = 0;
    if (parse_int64(s, &iv)) {
        *is_sym  = false;
        *imm_out = iv;
        return true;
    }
    *is_sym = true;
    size_t n = 0u;
    if (*s == '"') {
        s++;
        while (*s && *s != '"' && n + 1u < sym_sz) sym_out[n++] = *s++;
        if (*s == '"') s++;
    } else {
        while (*s && *s != '+' && *s != '-' && !isspace((unsigned char)*s) && n + 1u < sym_sz) {
            sym_out[n++] = *s++;
        }
    }
    sym_out[n] = '\0';
    s = skip_ws(s);
    *imm_out = 0;
    if (*s == '+' || *s == '-') {
        int64_t sign = (*s == '-') ? -1 : 1;
        s = skip_ws(s + 1);
        char *end = NULL;
        *imm_out = sign * (int64_t)strtoll(s, &end, 0);
    }
    return n > 0u;
}

static int split_operands(char *s, char *ops[], int max_ops) {
    int n = 0;
    char *p = s;
    while (*p && n < max_ops) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        ops[n++] = p;
        bool in_q = false;
        while (*p) {
            if (*p == '\\' && in_q && p[1]) { p += 2; continue; }
            if (*p == '"') { in_q = !in_q; p++; continue; }
            if (*p == ',' && !in_q) { *p++ = '\0'; break; }
            p++;
        }
        trim_right(ops[n - 1]);
    }
    return n;
}

static uint32_t enc_rrr(uint32_t op2, uint32_t op1, uint32_t r, uint32_t s, uint32_t t) {
    return ((op2 & 15u) << 20u) | ((op1 & 15u) << 16u) |
           ((r & 15u) << 12u) | ((s & 15u) << 8u) | ((t & 15u) << 4u);
}

static uint32_t enc_rri8(uint32_t imm8, uint32_t r, uint32_t s, uint32_t t) {
    return ((imm8 & 0xFFu) << 16u) | ((r & 15u) << 12u) |
           ((s & 15u) << 8u) | ((t & 15u) << 4u) | 2u;
}

static void emit_escaped_string(SecBuf *sb, const char *p, bool nul_term) {
    p = skip_ws(p);
    if (*p != '"') return;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p >= '0' && *p <= '7') {
                unsigned v = (unsigned)(*p - '0');
                if (p[1] >= '0' && p[1] <= '7') { p++; v = v * 8u + (unsigned)(*p - '0'); }
                if (p[1] >= '0' && p[1] <= '7') { p++; v = v * 8u + (unsigned)(*p - '0'); }
                sec_u8(sb, (uint8_t)(v & 0xFFu));
            } else {
                switch (*p) {
                    case 'n':  sec_u8(sb, '\n'); break;
                    case 'r':  sec_u8(sb, '\r'); break;
                    case 't':  sec_u8(sb, '\t'); break;
                    case '\\': sec_u8(sb, '\\'); break;
                    case '"':  sec_u8(sb, '"');  break;
                    case 'b':  sec_u8(sb, '\b'); break;
                    case 'f':  sec_u8(sb, '\f'); break;
                    default:   sec_u8(sb, (uint8_t)*p); break;
                }
            }
            p++;
        } else {
            sec_u8(sb, (uint8_t)*p++);
        }
    }
    if (nul_term) sec_u8(sb, 0u);
}

static bool assemble_file(AsmState *st, const char *path, int file_id) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "xtensa_as_ld: cannot open '%s'\n", path);
        return false;
    }

    SecKind cur_sec = SEC_TEXT;
    char line[4096];
    int lineno = 0;

    while (fgets(line, sizeof(line), fp)) {
        lineno++;
        strip_comment(line);
        char *p = (char *)skip_ws(line);
        if (*p == '\0') continue;

        /* Handle label(s) on this line: find ':' outside quotes */
        for (;;) {
            bool in_q = false;
            char *colon = NULL;
            for (char *q = p; *q; ++q) {
                if (*q == '"') { in_q = !in_q; continue; }
                if (!in_q && isspace((unsigned char)*q)) break;
                if (!in_q && *q == ':') { colon = q; break; }
            }
            if (!colon) break;
            *colon = '\0';
            char lbl[256];
            unquote_ident(p, lbl, sizeof(lbl));
            if (lbl[0]) {
                define_sym(st, lbl, file_id, cur_sec, (uint32_t)st->secs[cur_sec].len);
            }
            p = (char *)skip_ws(colon + 1);
            if (*p == '\0') break;
        }
        if (*p == '\0') continue;

        /* Extract mnemonic/directive */
        char mn[128];
        size_t mn_n = 0u;
        while (*p && !isspace((unsigned char)*p) && mn_n + 1u < sizeof(mn)) {
            mn[mn_n++] = *p++;
        }
        mn[mn_n] = '\0';
        p = (char *)skip_ws(p);

        /* Directives */
        if (mn[0] == '.') {
            if (strcmp(mn, ".text") == 0) {
                cur_sec = SEC_TEXT;
            } else if (strcmp(mn, ".data") == 0) {
                cur_sec = SEC_DATA;
            } else if (strcmp(mn, ".bss") == 0) {
                cur_sec = SEC_BSS;
            } else if (strcmp(mn, ".rodata") == 0) {
                cur_sec = SEC_RODATA;
            } else if (strcmp(mn, ".section") == 0) {
                if (strncmp(p, ".rodata", 7) == 0) cur_sec = SEC_RODATA;
                else if (strncmp(p, ".bss", 4) == 0 || strncmp(p, ".tbss", 5) == 0) cur_sec = SEC_BSS;
                else if (strncmp(p, ".text", 5) == 0) cur_sec = SEC_TEXT;
                else if (strncmp(p, ".note", 5) == 0 || strncmp(p, ".debug", 6) == 0) continue;
                else cur_sec = SEC_DATA;
            } else if (strcmp(mn, ".globl") == 0 || strcmp(mn, ".global") == 0) {
                char sym[256]; unquote_ident(p, sym, sizeof(sym));
                if (sym[0]) {
                    Sym *s = get_or_add_sym(st, sym, -1);
                    s->is_global = true;
                }
            } else if (strcmp(mn, ".weak") == 0) {
                char sym[256]; unquote_ident(p, sym, sizeof(sym));
                if (sym[0]) {
                    Sym *s = get_or_add_sym(st, sym, -1);
                    if (!s->defined) s->is_weak = true;
                }
            } else if (strcmp(mn, ".p2align") == 0) {
                char *ops[4];
                int n = split_operands(p, ops, 4);
                int64_t pow2 = 0;
                if (n >= 1 && parse_int64(ops[0], &pow2) && pow2 >= 0 && pow2 <= 16) {
                    sec_align(&st->secs[cur_sec], (size_t)1u << (unsigned)pow2, 0u);
                }
            } else if (strcmp(mn, ".align") == 0 || strcmp(mn, ".balign") == 0) {
                int64_t al = 1;
                if (parse_int64(p, &al) && al > 1) {
                    sec_align(&st->secs[cur_sec], (size_t)al, 0u);
                }
            } else if (strcmp(mn, ".literal_position") == 0) {
                sec_align(&st->secs[cur_sec], 4u, 0u);
            } else if (strcmp(mn, ".literal") == 0) {
                char *ops[4];
                int n = split_operands(p, ops, 4);
                if (n >= 2) {
                    sec_align(&st->secs[cur_sec], 4u, 0u);
                    char lbl[256]; unquote_ident(ops[0], lbl, sizeof(lbl));
                    define_sym(st, lbl, file_id, cur_sec, (uint32_t)st->secs[cur_sec].len);
                    bool is_sym = false; char sn[256]; int64_t iv = 0;
                    if (!parse_expr(ops[1], &is_sym, sn, sizeof(sn), &iv)) {
                        fprintf(stderr, "%s:%d: bad .literal expr '%s'\n", path, lineno, ops[1]);
                        fclose(fp); return false;
                    }
                    if (is_sym) {
                        add_fixup(st, FIX_ABS32, cur_sec, (uint32_t)st->secs[cur_sec].len, sn, file_id, iv);
                        sec_u32(&st->secs[cur_sec], 0u);
                    } else {
                        sec_u32(&st->secs[cur_sec], (uint32_t)iv);
                    }
                }
            } else if (strcmp(mn, ".byte") == 0) {
                char *ops[64]; int n = split_operands(p, ops, 64);
                for (int i = 0; i < n; ++i) {
                    int64_t v = 0;
                    if (parse_int64(ops[i], &v)) sec_u8(&st->secs[cur_sec], (uint8_t)(v & 0xFF));
                }
            } else if (strcmp(mn, ".short") == 0 || strcmp(mn, ".2byte") == 0 || strcmp(mn, ".hword") == 0) {
                char *ops[64]; int n = split_operands(p, ops, 64);
                for (int i = 0; i < n; ++i) {
                    int64_t v = 0;
                    if (parse_int64(ops[i], &v)) sec_u16(&st->secs[cur_sec], (uint16_t)(v & 0xFFFF));
                }
            } else if (strcmp(mn, ".word") == 0 || strcmp(mn, ".long") == 0 || strcmp(mn, ".4byte") == 0) {
                char *ops[64]; int n = split_operands(p, ops, 64);
                for (int i = 0; i < n; ++i) {
                    /* Check for symA [+ imm] - symB relative difference */
                    char *minus = strstr(ops[i], " - ");
                    if (minus && !isdigit((unsigned char)minus[3]) && minus[3] != '-') {
                        *minus = '\0';
                        bool is_sym = false; char sn[256]; int64_t iv = 0;
                        char subn[256];
                        unquote_ident(minus + 3, subn, sizeof(subn));
                        if (!parse_expr(ops[i], &is_sym, sn, sizeof(sn), &iv) || !is_sym) {
                            fprintf(stderr, "%s:%d: bad .word diff expr\n", path, lineno);
                            fclose(fp); return false;
                        }
                        add_fixup(st, FIX_REL32_DIFF, cur_sec, (uint32_t)st->secs[cur_sec].len, sn, file_id, iv);
                        st->fixups[st->fix_len - 1u].sub_sym = xstrdup(subn);
                        sec_u32(&st->secs[cur_sec], 0u);
                        continue;
                    }
                    bool is_sym = false; char sn[256]; int64_t iv = 0;
                    if (!parse_expr(ops[i], &is_sym, sn, sizeof(sn), &iv)) {
                        fprintf(stderr, "%s:%d: bad .word expr '%s'\n", path, lineno, ops[i]);
                        fclose(fp); return false;
                    }
                    if (is_sym) {
                        add_fixup(st, FIX_ABS32, cur_sec, (uint32_t)st->secs[cur_sec].len, sn, file_id, iv);
                        sec_u32(&st->secs[cur_sec], 0u);
                    } else {
                        sec_u32(&st->secs[cur_sec], (uint32_t)iv);
                    }
                }
            } else if (strcmp(mn, ".quad") == 0 || strcmp(mn, ".8byte") == 0) {
                char *ops[32]; int n = split_operands(p, ops, 32);
                for (int i = 0; i < n; ++i) {
                    int64_t v = 0;
                    if (parse_int64(ops[i], &v)) {
                        uint64_t uv = (uint64_t)v;
                        sec_u32(&st->secs[cur_sec], (uint32_t)(uv & 0xFFFFFFFFu));
                        sec_u32(&st->secs[cur_sec], (uint32_t)(uv >> 32u));
                    }
                }
            } else if (strcmp(mn, ".zero") == 0 || strcmp(mn, ".space") == 0 || strcmp(mn, ".skip") == 0) {
                char *ops[4]; int n = split_operands(p, ops, 4);
                int64_t cnt = 0, fill = 0;
                if (n >= 1 && parse_int64(ops[0], &cnt) && cnt > 0) {
                    if (n >= 2) (void)parse_int64(ops[1], &fill);
                    for (int64_t k = 0; k < cnt; ++k) sec_u8(&st->secs[cur_sec], (uint8_t)(fill & 0xFF));
                }
            } else if (strcmp(mn, ".ascii") == 0) {
                emit_escaped_string(&st->secs[cur_sec], p, false);
            } else if (strcmp(mn, ".asciz") == 0 || strcmp(mn, ".string") == 0) {
                emit_escaped_string(&st->secs[cur_sec], p, true);
            } else if (strcmp(mn, ".set") == 0 || strcmp(mn, ".equ") == 0) {
                char *ops[4]; int n = split_operands(p, ops, 4);
                if (n >= 2) {
                    char lhs[256], rhs[256];
                    unquote_ident(ops[0], lhs, sizeof(lhs));
                    unquote_ident(ops[1], rhs, sizeof(rhs));
                    Sym *ts = find_sym(st, rhs, file_id);
                    if (ts && ts->defined) {
                        define_sym(st, lhs, file_id, ts->sec, ts->off);
                    }
                }
            } else if (strcmp(mn, ".type") == 0 || strcmp(mn, ".size") == 0 ||
                       strcmp(mn, ".file") == 0 || strcmp(mn, ".loc") == 0 ||
                       strcmp(mn, ".local") == 0 || strcmp(mn, ".ident") == 0 ||
                       strcmp(mn, ".hidden") == 0 ||
                       strncmp(mn, ".cfi_", 5) == 0) {
                /* Metadata directives ignored in static bare-metal image. */
            } else {
                fprintf(stderr, "%s:%d: unsupported directive '%s'\n", path, lineno, mn);
                fclose(fp); return false;
            }
            continue;
        }

        /* Instructions */
        char *ops[6];
        int nops = split_operands(p, ops, 6);
        SecBuf *sb = &st->secs[cur_sec];
        uint32_t pc_off = (uint32_t)sb->len;

        if (strcmp(mn, "ret") == 0) {
            sec_u24(sb, 0x000080u);
        } else if (strcmp(mn, "ill") == 0) {
            sec_u24(sb, 0x000000u);
        } else if (strcmp(mn, "simcall") == 0) {
            sec_u24(sb, 0x005100u);
        } else if (strcmp(mn, "memw") == 0) {
            sec_u24(sb, 0x0020C0u);
        } else if (strcmp(mn, "nop") == 0) {
            sec_u24(sb, 0x0020F0u);
        } else if (strcmp(mn, "mov") == 0 && nops == 2) {
            int r = parse_reg(ops[0]), s = parse_reg(ops[1]);
            sec_u24(sb, enc_rrr(2u, 0u, (uint32_t)r, (uint32_t)s, (uint32_t)s));
        } else if (strcmp(mn, "moveqz") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(8u, 3u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "movnez") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(9u, 3u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "add") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(8u, 0u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "sub") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(12u, 0u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "and") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(1u, 0u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "or") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(2u, 0u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "xor") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(3u, 0u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "mull") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(8u, 2u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "quou") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(12u, 2u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "quos") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(13u, 2u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "remu") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(14u, 2u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "rems") == 0 && nops == 3) {
            sec_u24(sb, enc_rrr(15u, 2u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[2])));
        } else if (strcmp(mn, "ssl") == 0 && nops == 1) {
            sec_u24(sb, enc_rrr(4u, 0u, 1u, (uint32_t)parse_reg(ops[0]), 0u));
        } else if (strcmp(mn, "ssr") == 0 && nops == 1) {
            sec_u24(sb, enc_rrr(4u, 0u, 0u, (uint32_t)parse_reg(ops[0]), 0u));
        } else if (strcmp(mn, "sll") == 0 && nops == 2) {
            sec_u24(sb, enc_rrr(10u, 1u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), 0u));
        } else if (strcmp(mn, "srl") == 0 && nops == 2) {
            sec_u24(sb, enc_rrr(9u, 1u, (uint32_t)parse_reg(ops[0]), 0u, (uint32_t)parse_reg(ops[1])));
        } else if (strcmp(mn, "sra") == 0 && nops == 2) {
            sec_u24(sb, enc_rrr(11u, 1u, (uint32_t)parse_reg(ops[0]), 0u, (uint32_t)parse_reg(ops[1])));
        } else if (strcmp(mn, "slli") == 0 && nops == 3) {
            int64_t sa = 0; parse_int64(ops[2], &sa);
            uint32_t e = (uint32_t)(32 - sa);
            sec_u24(sb, enc_rrr((e >> 4u) & 1u, 1u, (uint32_t)parse_reg(ops[0]), (uint32_t)parse_reg(ops[1]), e & 15u));
        } else if (strcmp(mn, "srli") == 0 && nops == 3) {
            int64_t sa = 0; parse_int64(ops[2], &sa);
            sec_u24(sb, enc_rrr(4u, 1u, (uint32_t)parse_reg(ops[0]), (uint32_t)sa & 15u, (uint32_t)parse_reg(ops[1])));
        } else if (strcmp(mn, "extui") == 0 && nops == 4) {
            int64_t sa = 0, mk = 1; parse_int64(ops[2], &sa); parse_int64(ops[3], &mk);
            sec_u24(sb, enc_rrr((uint32_t)(mk - 1) & 15u, 4u | (((uint32_t)sa >> 4u) & 1u),
                                (uint32_t)parse_reg(ops[0]), (uint32_t)sa & 15u, (uint32_t)parse_reg(ops[1])));
        } else if (strcmp(mn, "srai") == 0 && nops == 3) {
            int64_t sa = 0; parse_int64(ops[2], &sa);
            sec_u24(sb, enc_rrr(2u | (((uint32_t)sa >> 4u) & 1u), 1u,
                                (uint32_t)parse_reg(ops[0]), (uint32_t)sa & 15u, (uint32_t)parse_reg(ops[1])));
        } else if (strcmp(mn, "movi") == 0 && nops == 2) {
            int t = parse_reg(ops[0]); int64_t imm = 0; parse_int64(ops[1], &imm);
            uint32_t u = (uint32_t)imm;
            sec_u24(sb, enc_rri8(u & 0xFFu, 10u, (u >> 8u) & 15u, (uint32_t)t));
        } else if (strcmp(mn, "addi") == 0 && nops == 3) {
            int64_t imm = 0; parse_int64(ops[2], &imm);
            sec_u24(sb, enc_rri8((uint32_t)imm & 0xFFu, 12u, (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[0])));
        } else if (strcmp(mn, "addmi") == 0 && nops == 3) {
            int64_t imm = 0; parse_int64(ops[2], &imm);
            sec_u24(sb, enc_rri8((uint32_t)(imm >> 8) & 0xFFu, 13u, (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[0])));
        } else if ((strcmp(mn, "l8ui") == 0 || strcmp(mn, "l16ui") == 0 || strcmp(mn, "l16si") == 0 ||
                    strcmp(mn, "l32i") == 0 || strcmp(mn, "s8i") == 0 || strcmp(mn, "s16i") == 0 ||
                    strcmp(mn, "s32i") == 0) && nops == 3) {
            int64_t imm = 0; parse_int64(ops[2], &imm);
            uint32_t r = 0u, sh = 0u;
            if (strcmp(mn, "l8ui") == 0)       { r = 0u; sh = 0u; }
            else if (strcmp(mn, "l16ui") == 0) { r = 1u; sh = 1u; }
            else if (strcmp(mn, "l32i") == 0)  { r = 2u; sh = 2u; }
            else if (strcmp(mn, "s8i") == 0)   { r = 4u; sh = 0u; }
            else if (strcmp(mn, "s16i") == 0)  { r = 5u; sh = 1u; }
            else if (strcmp(mn, "s32i") == 0)  { r = 6u; sh = 2u; }
            else                               { r = 9u; sh = 1u; } /* l16si */
            sec_u24(sb, enc_rri8(((uint32_t)imm >> sh) & 0xFFu, r,
                                 (uint32_t)parse_reg(ops[1]), (uint32_t)parse_reg(ops[0])));
        } else if (strcmp(mn, "l32r") == 0 && nops == 2) {
            int t = parse_reg(ops[0]);
            char lbl[256]; unquote_ident(ops[1], lbl, sizeof(lbl));
            add_fixup(st, FIX_L32R, cur_sec, pc_off, lbl, file_id, 0);
            sec_u24(sb, ((uint32_t)t << 4u) | 1u);
        } else if (strcmp(mn, "call0") == 0 && nops == 1) {
            char lbl[256]; unquote_ident(ops[0], lbl, sizeof(lbl));
            add_fixup(st, FIX_CALL0, cur_sec, pc_off, lbl, file_id, 0);
            sec_u24(sb, 5u);
        } else if (strcmp(mn, "callx0") == 0 && nops == 1) {
            sec_u24(sb, ((uint32_t)parse_reg(ops[0]) << 8u) | (12u << 4u));
        } else if (strcmp(mn, "j") == 0 && nops == 1) {
            char lbl[256]; unquote_ident(ops[0], lbl, sizeof(lbl));
            add_fixup(st, FIX_J, cur_sec, pc_off, lbl, file_id, 0);
            sec_u24(sb, 6u);
        } else if (strcmp(mn, "jx") == 0 && nops == 1) {
            sec_u24(sb, ((uint32_t)parse_reg(ops[0]) << 8u) | (10u << 4u));
        } else if ((strcmp(mn, "beq") == 0 || strcmp(mn, "blt") == 0 || strcmp(mn, "bltu") == 0 ||
                    strcmp(mn, "bne") == 0 || strcmp(mn, "bge") == 0 || strcmp(mn, "bgeu") == 0) && nops == 3) {
            uint32_t r = (strcmp(mn, "beq") == 0) ? 1u : (strcmp(mn, "blt") == 0) ? 2u :
                         (strcmp(mn, "bltu") == 0) ? 3u : (strcmp(mn, "bne") == 0) ? 9u :
                         (strcmp(mn, "bge") == 0) ? 10u : 11u;
            char lbl[256]; unquote_ident(ops[2], lbl, sizeof(lbl));
            add_fixup(st, FIX_BCC, cur_sec, pc_off, lbl, file_id, 0);
            sec_u24(sb, (r << 12u) | ((uint32_t)parse_reg(ops[0]) << 8u) | ((uint32_t)parse_reg(ops[1]) << 4u) | 7u);
        } else if ((strcmp(mn, "beqz") == 0 || strcmp(mn, "bnez") == 0 ||
                    strcmp(mn, "bltz") == 0 || strcmp(mn, "bgez") == 0) && nops == 2) {
            uint32_t m = (strcmp(mn, "beqz") == 0) ? 0u : (strcmp(mn, "bnez") == 0) ? 1u :
                         (strcmp(mn, "bltz") == 0) ? 2u : 3u;
            char lbl[256]; unquote_ident(ops[1], lbl, sizeof(lbl));
            add_fixup(st, FIX_BCCZ, cur_sec, pc_off, lbl, file_id, 0);
            sec_u24(sb, ((uint32_t)parse_reg(ops[0]) << 8u) | (m << 6u) | (1u << 4u) | 6u);
        } else {
            fprintf(stderr, "%s:%d: unsupported Xtensa instruction '%s' (nops=%d)\n", path, lineno, mn, nops);
            fclose(fp); return false;
        }
    }

    fclose(fp);
    return true;
}

static uint32_t align_up(uint32_t v, uint32_t al) {
    return (v + al - 1u) & ~(al - 1u);
}

int main(int argc, char **argv) {
    const char *out_path = NULL;
    AsmState st;
    memset(&st, 0, sizeof(st));

    int fid = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else {
            if (!assemble_file(&st, argv[i], fid++)) return 1;
            /* Align section tails between input files so functions stay 4B aligned. */
            sec_align(&st.secs[SEC_TEXT],   4u, 0u);
            sec_align(&st.secs[SEC_RODATA], 4u, 0u);
            sec_align(&st.secs[SEC_DATA],   8u, 0u);
            sec_align(&st.secs[SEC_BSS],    8u, 0u);
        }
    }
    if (!out_path) {
        fprintf(stderr, "usage: xtensa_as_ld -o out.elf input.s ...\n");
        return 1;
    }

    /* Layout sections in dc232b RAM starting at 0xD0001000. */
    uint32_t cur = 0xD0001000u;
    for (int s = 0; s < 4; ++s) {
        cur = align_up(cur, 16u);
        st.secs[s].vaddr = cur;
        cur += (uint32_t)st.secs[s].len;
    }

    /* Resolve all fixups. */
    for (size_t i = 0u; i < st.fix_len; ++i) {
        Fixup *f = &st.fixups[i];
        Sym *sym = find_sym(&st, f->sym, f->file_id);
        if (!sym || !sym->defined) {
            fprintf(stderr, "xtensa_as_ld: undefined symbol '%s'\n", f->sym);
            return 1;
        }
        uint32_t target = (uint32_t)((int64_t)(st.secs[sym->sec].vaddr + sym->off) + f->addend);
        uint32_t pc     = st.secs[f->sec].vaddr + f->off;
        uint8_t *slot   = st.secs[f->sec].data + f->off;

        switch (f->kind) {
            case FIX_ABS32:
                write_u32_at(slot, target);
                break;
            case FIX_REL32_DIFF: {
                Sym *bsym = find_sym(&st, f->sub_sym, f->file_id);
                if (!bsym || !bsym->defined) {
                    fprintf(stderr, "xtensa_as_ld: undefined base symbol '%s'\n", f->sub_sym);
                    return 1;
                }
                uint32_t baddr = st.secs[bsym->sec].vaddr + bsym->off;
                write_u32_at(slot, (uint32_t)(target - baddr));
                break;
            }
            case FIX_L32R: {
                uint32_t base = (pc + 3u) & ~3u;
                int32_t diff = (int32_t)(target - base);
                if ((diff & 3) != 0 || diff >= 0 || diff < -262144) {
                    fprintf(stderr, "xtensa_as_ld: l32r '%s' out of range (pc=0x%x target=0x%x diff=%d)\n",
                            f->sym, pc, target, diff);
                    return 1;
                }
                uint32_t w = read_u24_at(slot);
                w |= (((uint32_t)(diff >> 2) & 0xFFFFu) << 8u);
                write_u24_at(slot, w);
                break;
            }
            case FIX_CALL0: {
                uint32_t base = (pc + 4u) & ~3u;
                int32_t diff = (int32_t)(target - base);
                if ((diff & 3) != 0 || diff < -524288 || diff > 524284) {
                    fprintf(stderr, "xtensa_as_ld: call0 '%s' out of range (diff=%d)\n", f->sym, diff);
                    return 1;
                }
                uint32_t w = read_u24_at(slot);
                w |= (((uint32_t)(diff >> 2) & 0x3FFFFu) << 6u);
                write_u24_at(slot, w);
                break;
            }
            case FIX_J: {
                int32_t diff = (int32_t)(target - (pc + 4u));
                if (diff < -131072 || diff > 131071) {
                    fprintf(stderr, "xtensa_as_ld: j '%s' out of range (diff=%d)\n", f->sym, diff);
                    return 1;
                }
                uint32_t w = read_u24_at(slot);
                w |= (((uint32_t)diff & 0x3FFFFu) << 6u);
                write_u24_at(slot, w);
                break;
            }
            case FIX_BCC: {
                int32_t diff = (int32_t)(target - (pc + 4u));
                if (diff < -128 || diff > 127) {
                    fprintf(stderr, "xtensa_as_ld: bcc '%s' out of range (diff=%d)\n", f->sym, diff);
                    return 1;
                }
                uint32_t w = read_u24_at(slot);
                w |= (((uint32_t)diff & 0xFFu) << 16u);
                write_u24_at(slot, w);
                break;
            }
            case FIX_BCCZ: {
                int32_t diff = (int32_t)(target - (pc + 4u));
                if (diff < -2048 || diff > 2047) {
                    fprintf(stderr, "xtensa_as_ld: bccz '%s' out of range (diff=%d)\n", f->sym, diff);
                    return 1;
                }
                uint32_t w = read_u24_at(slot);
                w |= (((uint32_t)diff & 0xFFFu) << 12u);
                write_u24_at(slot, w);
                break;
            }
        }
    }

    Sym *entry_sym = find_sym(&st, "_start", -1);
    if (!entry_sym || !entry_sym->defined) {
        fprintf(stderr, "xtensa_as_ld: missing _start symbol\n");
        return 1;
    }
    uint32_t start_addr = st.secs[entry_sym->sec].vaddr + entry_sym->off;

    /* Reset stub at 0xFE000000: j +4; .byte 0; .word _start; l32r a0, -4; jx a0 */
    uint8_t reset[16];
    memset(reset, 0, sizeof(reset));
    write_u24_at(reset + 0u, (4u << 6u) | 6u);
    write_u32_at(reset + 4u, start_addr);
    write_u24_at(reset + 8u, (0xFFFFu << 8u) | 1u);
    write_u24_at(reset + 11u, (10u << 4u));

    /* RAM image from 0xD0000000 through end of .data/.bss */
    uint32_t ram_end    = cur;
    uint32_t ram_filesz = st.secs[SEC_BSS].vaddr - 0xD0000000u;
    uint32_t ram_memsz  = ram_end - 0xD0000000u;
    if (ram_filesz < 0x1000u) ram_filesz = 0x1000u;
    if (ram_memsz < ram_filesz) ram_memsz = ram_filesz;

    uint8_t *ram = (uint8_t *)calloc(1u, ram_filesz);
    if (!ram) abort();

    /* Kernel/User exception trap handler at 0xD00003C0 & 0xD0000340 & 0xD0000300: exit(132) via simcall */
    static const uint32_t EXC_OFFS[3] = { 0x300u, 0x340u, 0x3C0u };
    for (int k = 0; k < 3; ++k) {
        uint8_t *ep = ram + EXC_OFFS[k];
        write_u24_at(ep + 0u, enc_rri8(1u, 10u, 0u, 2u));   /* movi a2, 1 (SYS_exit) */
        write_u24_at(ep + 3u, enc_rri8(132u, 10u, 0u, 3u)); /* movi a3, 132 */
        write_u24_at(ep + 6u, 0x005100u);                   /* simcall */
    }
    for (int s = 0; s < 3; ++s) {
        if (st.secs[s].len > 0u) {
            memcpy(ram + (st.secs[s].vaddr - 0xD0000000u), st.secs[s].data, st.secs[s].len);
        }
    }

    /* Emit ELF32 LE EM_XTENSA=94 */
    uint32_t off0 = 0x100u;
    uint32_t off1 = 0x1000u;
    size_t elf_sz = (size_t)off1 + (size_t)ram_filesz;
    uint8_t *elf = (uint8_t *)calloc(1u, elf_sz);
    if (!elf) abort();

    elf[0] = 0x7Fu; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 1u; elf[5] = 1u; elf[6] = 1u;
    elf[16] = 2u;                  /* ET_EXEC */
    elf[18] = 94u;                 /* EM_XTENSA */
    write_u32_at(elf + 20u, 1u);   /* EV_CURRENT */
    write_u32_at(elf + 24u, 0xFE000000u); /* e_entry */
    write_u32_at(elf + 28u, 52u);  /* e_phoff */
    elf[40] = 52u;                 /* e_ehsize */
    elf[42] = 32u;                 /* e_phentsize */
    elf[44] = 2u;                  /* e_phnum */

    /* PHDR 0: Reset stub at 0xFE000000 */
    write_u32_at(elf + 52u, 1u);
    write_u32_at(elf + 56u, off0);
    write_u32_at(elf + 60u, 0xFE000000u);
    write_u32_at(elf + 64u, 0xFE000000u);
    write_u32_at(elf + 68u, (uint32_t)sizeof(reset));
    write_u32_at(elf + 72u, (uint32_t)sizeof(reset));
    write_u32_at(elf + 76u, 5u);
    write_u32_at(elf + 80u, 0x1000u);

    /* PHDR 1: RAM image at 0xD0000000 */
    write_u32_at(elf + 84u, 1u);
    write_u32_at(elf + 88u, off1);
    write_u32_at(elf + 92u, 0xD0000000u);
    write_u32_at(elf + 96u, 0xD0000000u);
    write_u32_at(elf + 100u, ram_filesz);
    write_u32_at(elf + 104u, ram_memsz);
    write_u32_at(elf + 108u, 7u);
    write_u32_at(elf + 112u, 0x1000u);

    memcpy(elf + off0, reset, sizeof(reset));
    memcpy(elf + off1, ram, ram_filesz);

    FILE *of = fopen(out_path, "wb");
    if (!of || fwrite(elf, 1u, elf_sz, of) != elf_sz) {
        fprintf(stderr, "xtensa_as_ld: failed to write '%s'\n", out_path);
        return 1;
    }
    fclose(of);

    free(elf);
    free(ram);
    for (int s = 0; s < 4; ++s) free(st.secs[s].data);
    for (size_t i = 0u; i < st.sym_len; ++i) free(st.syms[i].name);
    for (size_t i = 0u; i < st.fix_len; ++i) free(st.fixups[i].sym);
    free(st.syms);
    free(st.fixups);
    return 0;
}
