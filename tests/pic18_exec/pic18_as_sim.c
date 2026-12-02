/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Real Two-Pass Microchip PIC18 Assembler + Linker + Exact DS39631E TCY Simulator.
 *
 * Reference CPU: Microchip PIC18F4520 / PIC18F46K22 (DS39631E Table 24-2 / DS41412F).
 *   - 16-bit instruction words; 1-word and 2-word instructions (MOVFF, LFSR, GOTO, CALL)
 *   - Exact TCY timing:
 *       1 TCY: ALU, MOVLW/MOVWF/MOVF/CLRF/SETF/COMF/NEGF/INCF/DECF, shifts/rotates/SWAPF,
 *              BSF/BCF/BTG, MULWF/MULLW (single-cycle 8x8->16 HW mul!), NOP,
 *              not-taken conditional branches & skips
 *       2 TCY: MOVFF, LFSR, BRA, RCALL, GOTO, CALL, RETURN, RETLW, PCL writes,
 *              taken conditional branches, taken skip over 1-word instruction
 *       3 TCY: taken skip over 2-word instruction (MOVFF/LFSR/GOTO/CALL)
 *   - 64 KiB linear data RAM (0x0000..0xFFFF) + 64K-word program memory (Harvard)
 *   - Access Bank registers: R0..R7 (0x00..0x0F), T0..T2 (0x10..0x15), AT0..AT9 (0x16..0x1F)
 *   - Hardware SFRs (0xFFD8..0xFFFA): STATUS, FSR2/1/0 (+INDF/POSTINC/POSTDEC/PREINC/PLUSW),
 *     WREG, PRODL/PRODH, PCL/PCLATH
 *   - MMIO: 0xFFF0 (write -> stdout putchar), 0xFFF1 (write -> exit(val & 0xFF))
 *   - --cycles: exact per-symbol and total TCY profiler
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * 1. Architectural Constants & SFR Addresses
 * ========================================================================= */

#define PIC18_MAX_PROG   65536u
#define PIC18_MAX_RAM    65536u
#define PIC18_STACK_TOP  0xFC00u
#define PIC18_DATA_BASE  0x0200u
#define PIC18_HW_STK_MAX 256u

#define SFR_STATUS   0xFFD8u
#define SFR_FSR2L    0xFFD9u
#define SFR_FSR2H    0xFFDAu
#define SFR_PLUSW2   0xFFDBu
#define SFR_PREINC2  0xFFDCu
#define SFR_POSTDEC2 0xFFDDu
#define SFR_POSTINC2 0xFFDEu
#define SFR_INDF2    0xFFDFu

#define SFR_FSR1L    0xFFE1u
#define SFR_FSR1H    0xFFE2u
#define SFR_PLUSW1   0xFFE3u
#define SFR_PREINC1  0xFFE4u
#define SFR_POSTDEC1 0xFFE5u
#define SFR_POSTINC1 0xFFE6u
#define SFR_INDF1    0xFFE7u

#define SFR_WREG     0xFFE8u
#define SFR_FSR0L    0xFFE9u
#define SFR_FSR0H    0xFFEAu
#define SFR_PLUSW0   0xFFEBu
#define SFR_PREINC0  0xFFECu
#define SFR_POSTDEC0 0xFFEDu
#define SFR_POSTINC0 0xFFEEu
#define SFR_INDF0    0xFFEFu

#define SFR_MMIO_PUTC 0xFFF0u
#define SFR_MMIO_EXIT 0xFFF1u
#define SFR_PRODL     0xFFF3u
#define SFR_PRODH     0xFFF4u
#define SFR_PCL       0xFFF9u
#define SFR_PCLATH    0xFFFAu
#define SFR_STKPTR    0xFFFCu
#define SFR_TOSL      0xFFFDu
#define SFR_TOSH      0xFFFEu

#define ST_C  0x01u
#define ST_DC 0x02u
#define ST_Z  0x04u
#define ST_OV 0x08u
#define ST_N  0x10u

/* =========================================================================
 * 2. Instruction Representation
 * ========================================================================= */

typedef enum {
    OP_NOP = 0,
    OP_MOVLW, OP_MOVWF, OP_MOVF, OP_MOVFF, OP_LFSR,
    OP_CLRF, OP_SETF, OP_COMF, OP_NEGF, OP_INCF, OP_DECF,
    OP_ADDWF, OP_ADDWFC, OP_SUBWF, OP_SUBWFB, OP_SUBFWB,
    OP_ADDLW, OP_SUBLW,
    OP_ANDWF, OP_ANDLW, OP_IORWF, OP_IORLW, OP_XORWF, OP_XORLW,
    OP_RLCF, OP_RRCF, OP_RLNCF, OP_RRNCF, OP_SWAPF,
    OP_BSF, OP_BCF, OP_BTG,
    OP_MULWF, OP_MULLW,
    OP_BTFSC, OP_BTFSS,
    OP_CPFSEQ, OP_CPFSLT, OP_CPFSGT,
    OP_DECFSZ, OP_INCFSZ, OP_DECFSNZ, OP_INCFSNZ, OP_TSTFSZ,
    OP_BRA, OP_BZ, OP_BNZ, OP_BC, OP_BNC, OP_BN, OP_BNN, OP_BOV, OP_BNOV,
    OP_GOTO, OP_CALL, OP_RCALL, OP_RETURN, OP_RETLW,
    OP_TRAP
} Pic18Op;

typedef enum {
    EXPR_NONE = 0,
    EXPR_IMM,
    EXPR_SYM,       /* sym + off */
    EXPR_SYM_DIFF,  /* sym - sym2 + off */
    EXPR_LO_SYM,    /* (sym + off) & 0xFF */
    EXPR_HI_SYM     /* ((sym + off) >> 8) & 0xFF */
} ExprKind;

typedef struct {
    ExprKind kind;
    int64_t  imm;
    char     sym[128];
    char     sym2[128];
} AsmExpr;

typedef struct {
    Pic18Op  op;
    uint8_t  words;     /* 1 or 2 program words */
    uint16_t f;         /* primary file register address (or fs for MOVFF, or n for LFSR) */
    uint16_t fd;        /* secondary file register (MOVFF) or bit index or dest (0=W, 1=F) */
    uint16_t imm;       /* resolved 8-bit/16-bit immediate or target PC */
    AsmExpr  expr;      /* unresolved expression for Pass 2 */
    int32_t  chunk_id;  /* owning function chunk for GC */
    int32_t  sym_id;    /* owning function symbol for --cycles */
} Pic18Inst;

/* =========================================================================
 * 3. Symbol Table, Chunks & Relocations
 * ========================================================================= */

typedef struct {
    char     name[128];
    bool     defined;
    bool     is_weak;
    bool     is_code;
    uint16_t addr;
    int32_t  chunk_id;  /* for code symbols */
    int32_t  alias_of;  /* >=0 if .set/.equ alias to another symbol */
    uint64_t cycles;    /* --cycles accumulator */
    uint64_t calls;     /* call count */
} Sym;

typedef struct {
    uint32_t data_off;  /* offset into data_buf (before DATA_BASE) */
    uint8_t  size;      /* 1, 2, or 4 bytes */
    AsmExpr  expr;
} DataReloc;

typedef struct {
    char     name[128];
    int32_t  sym_id;
    uint32_t inst_start;
    uint32_t inst_count;
    bool     live;
} CodeChunk;

static Sym       *g_syms = NULL;
static uint32_t   g_nsyms = 0u, g_sym_cap = 0u;

static Pic18Inst *g_raw_insts = NULL;
static uint32_t   g_nraw = 0u, g_raw_cap = 0u;

static CodeChunk *g_chunks = NULL;
static uint32_t   g_nchunks = 0u, g_chunk_cap = 0u;

static uint8_t    g_data_buf[PIC18_MAX_RAM];
static uint32_t   g_data_len = 0u;

static DataReloc *g_drelocs = NULL;
static uint32_t   g_ndrelocs = 0u, g_dreloc_cap = 0u;

/* Linked program image (indexed by word PC) */
static Pic18Inst  g_prog[PIC18_MAX_PROG];
static uint32_t   g_prog_words = 0u;

static int32_t find_sym(const char *name) {
    for (uint32_t i = 0u; i < g_nsyms; ++i) {
        if (strcmp(g_syms[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

static int32_t intern_sym(const char *name) {
    int32_t id = find_sym(name);
    if (id >= 0) return id;
    if (g_nsyms == g_sym_cap) {
        g_sym_cap = g_sym_cap ? g_sym_cap * 2u : 512u;
        g_syms = (Sym *)realloc(g_syms, g_sym_cap * sizeof(Sym));
        if (!g_syms) abort();
    }
    id = (int32_t)g_nsyms++;
    memset(&g_syms[id], 0, sizeof(Sym));
    snprintf(g_syms[id].name, sizeof(g_syms[id].name), "%s", name);
    g_syms[id].chunk_id = -1;
    g_syms[id].alias_of = -1;
    return id;
}

static void scope_sym(int file_idx, const char *raw, char *out, size_t cap) {
    if (raw[0] == '.' && raw[1] == 'L') {
        snprintf(out, cap, "__F%d_%s", file_idx, raw);
    } else {
        snprintf(out, cap, "%s", raw);
    }
}

static uint32_t push_raw_inst(Pic18Inst ins) {
    if (g_nraw == g_raw_cap) {
        g_raw_cap = g_raw_cap ? g_raw_cap * 2u : 4096u;
        g_raw_insts = (Pic18Inst *)realloc(g_raw_insts, g_raw_cap * sizeof(Pic18Inst));
        if (!g_raw_insts) abort();
    }
    uint32_t idx = g_nraw++;
    g_raw_insts[idx] = ins;
    return idx;
}

static int32_t start_chunk(const char *name, int32_t sym_id) {
    if (g_nchunks == g_chunk_cap) {
        g_chunk_cap = g_chunk_cap ? g_chunk_cap * 2u : 256u;
        g_chunks = (CodeChunk *)realloc(g_chunks, g_chunk_cap * sizeof(CodeChunk));
        if (!g_chunks) abort();
    }
    int32_t cid = (int32_t)g_nchunks++;
    memset(&g_chunks[cid], 0, sizeof(CodeChunk));
    snprintf(g_chunks[cid].name, sizeof(g_chunks[cid].name), "%s", name);
    g_chunks[cid].sym_id     = sym_id;
    g_chunks[cid].inst_start = g_nraw;
    g_chunks[cid].inst_count = 0u;
    return cid;
}

static void add_data_reloc(uint32_t off, uint8_t sz, AsmExpr ex) {
    if (g_ndrelocs == g_dreloc_cap) {
        g_dreloc_cap = g_dreloc_cap ? g_dreloc_cap * 2u : 256u;
        g_drelocs = (DataReloc *)realloc(g_drelocs, g_dreloc_cap * sizeof(DataReloc));
        if (!g_drelocs) abort();
    }
    g_drelocs[g_ndrelocs].data_off = off;
    g_drelocs[g_ndrelocs].size     = sz;
    g_drelocs[g_ndrelocs].expr     = ex;
    g_ndrelocs++;
}

/* =========================================================================
 * 4. Register Name Lookup & Parsing Helpers
 * ========================================================================= */

static bool str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool lookup_reg(const char *tok, uint16_t *out_addr) {
    /* GP pairs R0L/H..R7L/H at 0x00..0x0F */
    if ((tok[0] == 'R' || tok[0] == 'r') && tok[1] >= '0' && tok[1] <= '7' &&
        (tok[2] == 'L' || tok[2] == 'l' || tok[2] == 'H' || tok[2] == 'h') && tok[3] == '\0') {
        uint16_t idx = (uint16_t)(tok[1] - '0');
        *out_addr = (uint16_t)(idx * 2u + ((tok[2] == 'H' || tok[2] == 'h') ? 1u : 0u));
        return true;
    }
    /* Scratch pairs T0L/H..T2L/H at 0x10..0x15 */
    if ((tok[0] == 'T' || tok[0] == 't') && tok[1] >= '0' && tok[1] <= '2' &&
        (tok[2] == 'L' || tok[2] == 'l' || tok[2] == 'H' || tok[2] == 'h') && tok[3] == '\0') {
        uint16_t idx = (uint16_t)(tok[1] - '0');
        *out_addr = (uint16_t)(0x10u + idx * 2u + ((tok[2] == 'H' || tok[2] == 'h') ? 1u : 0u));
        return true;
    }
    /* Emitter temps AT0..AT9 at 0x16..0x1F */
    if ((tok[0] == 'A' || tok[0] == 'a') && (tok[1] == 'T' || tok[1] == 't') &&
        tok[2] >= '0' && tok[2] <= '9' && tok[3] == '\0') {
        *out_addr = (uint16_t)(0x16u + (uint16_t)(tok[2] - '0'));
        return true;
    }
    static const struct { const char *n; uint16_t a; } SFRS[] = {
        { "STATUS",   SFR_STATUS   }, { "WREG",     SFR_WREG     },
        { "PRODL",    SFR_PRODL    }, { "PRODH",    SFR_PRODH    },
        { "PCL",      SFR_PCL      }, { "PCLATH",   SFR_PCLATH   },
        { "FSR0L",    SFR_FSR0L    }, { "FSR0H",    SFR_FSR0H    },
        { "INDF0",    SFR_INDF0    }, { "POSTINC0", SFR_POSTINC0 },
        { "POSTDEC0", SFR_POSTDEC0 }, { "PREINC0",  SFR_PREINC0  },
        { "PLUSW0",   SFR_PLUSW0   },
        { "FSR1L",    SFR_FSR1L    }, { "FSR1H",    SFR_FSR1H    },
        { "INDF1",    SFR_INDF1    }, { "POSTINC1", SFR_POSTINC1 },
        { "POSTDEC1", SFR_POSTDEC1 }, { "PREINC1",  SFR_PREINC1  },
        { "PLUSW1",   SFR_PLUSW1   },
        { "FSR2L",    SFR_FSR2L    }, { "FSR2H",    SFR_FSR2H    },
        { "INDF2",    SFR_INDF2    }, { "POSTINC2", SFR_POSTINC2 },
        { "POSTDEC2", SFR_POSTDEC2 }, { "PREINC2",  SFR_PREINC2  },
        { "PLUSW2",   SFR_PLUSW2   },
        { "MMIO_PUTC", SFR_MMIO_PUTC }, { "MMIO_EXIT", SFR_MMIO_EXIT },
        { "STKPTR", SFR_STKPTR }, { "TOSL", SFR_TOSL }, { "TOSH", SFR_TOSH }
    };
    for (size_t i = 0u; i < sizeof(SFRS) / sizeof(SFRS[0]); ++i) {
        if (str_eq_ci(tok, SFRS[i].n)) { *out_addr = SFRS[i].a; return true; }
    }
    return false;
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0u && isspace((unsigned char)s[n - 1u])) s[--n] = '\0';
    return s;
}

static void strip_comment(char *line) {
    bool in_str = false;
    for (char *p = line; *p; ++p) {
        if (*p == '"' && (p == line || p[-1] != '\\')) in_str = !in_str;
        if (!in_str) {
            if (*p == ';' || *p == '#' || (*p == '/' && p[1] == '/')) {
                *p = '\0';
                return;
            }
        }
    }
}

static void unquote_sym(const char *src, char *dst, size_t cap) {
    size_t n = strlen(src);
    if (n >= 2u && src[0] == '"' && src[n - 1u] == '"') {
        size_t copy = n - 2u;
        if (copy >= cap) copy = cap - 1u;
        memcpy(dst, src + 1u, copy);
        dst[copy] = '\0';
    } else {
        snprintf(dst, cap, "%s", src);
    }
}

static bool parse_int64(const char *s, int64_t *out) {
    char *end = NULL;
    if (s[0] == '-') {
        long long v = strtoll(s, &end, 0);
        if (!end || end == s) return false;
        while (*end && isspace((unsigned char)*end)) end++;
        if (*end != '\0') return false;
        *out = (int64_t)v;
        return true;
    }
    unsigned long long uv = strtoull(s, &end, 0);
    if (!end || end == s) return false;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return false;
    *out = (int64_t)uv;
    return true;
}

static bool parse_int(const char *s, int32_t *out) {
    int64_t v = 0;
    if (!parse_int64(s, &v)) return false;
    *out = (int32_t)v;
    return true;
}

static bool parse_expr(int file_idx, const char *raw_in, AsmExpr *out) {
    memset(out, 0, sizeof(*out));
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", raw_in);
    char *s = trim_ws(buf);

    ExprKind kind = EXPR_SYM;
    if ((strncmp(s, "lo(", 3) == 0 || strncmp(s, "LO(", 3) == 0) && s[strlen(s) - 1u] == ')') {
        kind = EXPR_LO_SYM;
        s[strlen(s) - 1u] = '\0';
        s = trim_ws(s + 3);
    } else if ((strncmp(s, "hi(", 3) == 0 || strncmp(s, "HI(", 3) == 0) && s[strlen(s) - 1u] == ')') {
        kind = EXPR_HI_SYM;
        s[strlen(s) - 1u] = '\0';
        s = trim_ws(s + 3);
    }

    int64_t iv = 0;
    if (parse_int64(s, &iv)) {
        out->kind = EXPR_IMM;
        if (kind == EXPR_LO_SYM)      out->imm = iv & 0xFF;
        else if (kind == EXPR_HI_SYM) out->imm = (iv >> 8) & 0xFF;
        else                          out->imm = iv;
        return true;
    }

    /* Split optional "+ off" or "- off" outside quotes. */
    char *split = NULL;
    int sign = 1;
    bool in_q = false;
    for (char *p = s; *p; ++p) {
        if (*p == '"') in_q = !in_q;
        if (!in_q && p > s && (*p == '+' || *p == '-')) {
            split = p;
            sign = (*p == '+') ? 1 : -1;
        }
    }
    int32_t off = 0;
    if (split) {
        *split = '\0';
        char *rhs = trim_ws(split + 1);
        if (parse_int(rhs, &off)) {
            off *= sign;
        } else if (sign == -1 && kind == EXPR_SYM) {
            char unq2[128];
            unquote_sym(rhs, unq2, sizeof(unq2));
            scope_sym(file_idx, unq2, out->sym2, sizeof(out->sym2));
            kind = EXPR_SYM_DIFF;
        } else {
            return false;
        }
        s = trim_ws(s);
    }

    char unq[128];
    unquote_sym(s, unq, sizeof(unq));
    out->kind = kind;
    out->imm  = off;
    scope_sym(file_idx, unq, out->sym, sizeof(out->sym));
    return true;
}

static bool parse_file_reg(const char *tok, uint16_t *out) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", tok);
    char *s = trim_ws(buf);
    if (lookup_reg(s, out)) return true;
    int32_t iv = 0;
    if (parse_int(s, &iv)) {
        *out = (uint16_t)iv;
        return true;
    }
    return false;
}

/* Split comma-separated operands (respecting parentheses and quotes). */
static int split_ops(char *s, char *ops[], int max_ops) {
    int n = 0;
    char *p = trim_ws(s);
    if (!*p) return 0;
    int par = 0;
    bool in_q = false;
    ops[n++] = p;
    for (; *p && n < max_ops; ++p) {
        if (*p == '"' && (p == s || p[-1] != '\\')) in_q = !in_q;
        else if (!in_q) {
            if (*p == '(') par++;
            else if (*p == ')') par--;
            else if (*p == ',' && par == 0) {
                *p = '\0';
                ops[n - 1] = trim_ws(ops[n - 1]);
                ops[n++] = trim_ws(p + 1);
            }
        }
    }
    ops[n - 1] = trim_ws(ops[n - 1]);
    return n;
}

static uint32_t align_up(uint32_t v, uint32_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

/* =========================================================================
 * 5. Pass 1: Parse All Assembly Files
 * ========================================================================= */

typedef enum { SEC_TEXT = 0, SEC_DATA, SEC_BSS } SecKind;

static void parse_file(int file_idx, const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "pic18_as_sim: cannot open '%s'\n", path);
        exit(2);
    }

    SecKind sec = SEC_TEXT;
    int32_t cur_chunk = -1;
    int32_t cur_fn_sym = -1;
    char weak_pending[128] = "";

    char line[4096];
    uint32_t lno = 0u;
    while (fgets(line, sizeof(line), fp)) {
        lno++;
        strip_comment(line);
        char *s = trim_ws(line);
        if (!*s) continue;

        /* Handle labels (may be followed by directive/inst on same line). */
        while (true) {
            bool in_q = false;
            char *colon = NULL;
            for (char *p = s; *p; ++p) {
                if (*p == '"') in_q = !in_q;
                else if (!in_q && isspace((unsigned char)*p)) break;
                else if (!in_q && *p == ':') { colon = p; break; }
            }
            if (!colon) break;
            *colon = '\0';
            char raw_lbl[128], lbl[128];
            unquote_sym(trim_ws(s), raw_lbl, sizeof(raw_lbl));
            scope_sym(file_idx, raw_lbl, lbl, sizeof(lbl));
            int32_t sid = intern_sym(lbl);
            bool is_local = (raw_lbl[0] == '.' && raw_lbl[1] == 'L');
            bool is_weak  = (!is_local && strcmp(weak_pending, lbl) == 0);
            if (is_weak) weak_pending[0] = '\0';

            if (sec == SEC_TEXT) {
                if (!is_local) {
                    /* New top-level function chunk! */
                    if (!g_syms[sid].defined || (g_syms[sid].is_weak && !is_weak)) {
                        cur_chunk = start_chunk(lbl, sid);
                        cur_fn_sym = sid;
                        g_syms[sid].defined  = true;
                        g_syms[sid].is_weak  = is_weak;
                        g_syms[sid].is_code  = true;
                        g_syms[sid].chunk_id = cur_chunk;
                        g_syms[sid].addr     = 0u; /* offset within chunk */
                    } else {
                        /* Duplicate weak definition ignored: create dummy unreachable chunk. */
                        cur_chunk = start_chunk("__dead_weak", -1);
                        cur_fn_sym = -1;
                    }
                } else {
                    if (cur_chunk < 0) {
                        cur_chunk = start_chunk("__anon", -1);
                    }
                    g_syms[sid].defined  = true;
                    g_syms[sid].is_code  = true;
                    g_syms[sid].chunk_id = cur_chunk;
                    g_syms[sid].addr     = (uint16_t)g_chunks[cur_chunk].inst_count;
                }
            } else {
                if (!g_syms[sid].defined || (g_syms[sid].is_weak && !is_weak)) {
                    g_syms[sid].defined  = true;
                    g_syms[sid].is_weak  = is_weak;
                    g_syms[sid].is_code  = false;
                    g_syms[sid].addr     = (uint16_t)(PIC18_DATA_BASE + g_data_len);
                }
            }
            s = trim_ws(colon + 1);
            if (!*s) break;
        }
        if (!*s) continue;

        /* Directives */
        if (*s == '.') {
            char dir[64];
            char *p = s;
            size_t di = 0u;
            while (*p && !isspace((unsigned char)*p) && di + 1u < sizeof(dir)) dir[di++] = *p++;
            dir[di] = '\0';
            char *arg = trim_ws(p);

            if (strcmp(dir, ".text") == 0) {
                sec = SEC_TEXT;
            } else if (strcmp(dir, ".data") == 0) {
                sec = SEC_DATA;
            } else if (strcmp(dir, ".bss") == 0) {
                sec = SEC_BSS;
            } else if (strcmp(dir, ".section") == 0) {
                if (strncmp(arg, ".text", 5) == 0) sec = SEC_TEXT;
                else if (strstr(arg, "nobits") != NULL || strncmp(arg, ".bss", 4) == 0 ||
                         strncmp(arg, ".tbss", 5) == 0) sec = SEC_BSS;
                else sec = SEC_DATA;
            } else if (strcmp(dir, ".weak") == 0) {
                char u[128]; unquote_sym(arg, u, sizeof(u));
                scope_sym(file_idx, u, weak_pending, sizeof(weak_pending));
            } else if (strcmp(dir, ".globl") == 0 || strcmp(dir, ".global") == 0 ||
                       strcmp(dir, ".local") == 0 || strcmp(dir, ".type") == 0 ||
                       strcmp(dir, ".size") == 0 || strcmp(dir, ".ident") == 0 ||
                       strcmp(dir, ".file") == 0 || strcmp(dir, ".loc") == 0 ||
                       strcmp(dir, ".cfi_startproc") == 0 || strcmp(dir, ".cfi_endproc") == 0) {
                /* metadata */
            } else if (strcmp(dir, ".p2align") == 0 || strcmp(dir, ".align") == 0) {
                if (sec != SEC_TEXT) {
                    int32_t al = 0;
                    if (parse_int(arg, &al) && al > 0) {
                        uint32_t bytes = (strcmp(dir, ".p2align") == 0) ? (1u << (uint32_t)al) : (uint32_t)al;
                        if (bytes > 16u) bytes = 16u;
                        g_data_len = align_up(g_data_len, bytes);
                    }
                }
            } else if (strcmp(dir, ".zero") == 0 || strcmp(dir, ".space") == 0) {
                int32_t n = 0;
                if (parse_int(arg, &n) && n > 0) {
                    if (PIC18_DATA_BASE + g_data_len + (uint32_t)n >= PIC18_STACK_TOP) {
                        fprintf(stderr, "pic18_as_sim: data RAM overflow\n"); exit(2);
                    }
                    memset(g_data_buf + g_data_len, 0, (size_t)n);
                    g_data_len += (uint32_t)n;
                }
            } else if (strcmp(dir, ".ascii") == 0 || strcmp(dir, ".asciz") == 0 || strcmp(dir, ".string") == 0) {
                char *q = strchr(arg, '"');
                if (q) {
                    q++;
                    while (*q && *q != '"') {
                        uint8_t ch = (uint8_t)*q++;
                        if (ch == '\\' && *q) {
                            char e = *q++;
                            if (e == 'n') ch = '\n';
                            else if (e == 't') ch = '\t';
                            else if (e == 'r') ch = '\r';
                            else if (e == '\\') ch = '\\';
                            else if (e == '"') ch = '"';
                            else if (e >= '0' && e <= '7') {
                                int v = e - '0';
                                for (int k = 0; k < 2 && *q >= '0' && *q <= '7'; ++k) v = v * 8 + (*q++ - '0');
                                ch = (uint8_t)v;
                            } else ch = (uint8_t)e;
                        }
                        g_data_buf[g_data_len++] = ch;
                    }
                    if (strcmp(dir, ".ascii") != 0) g_data_buf[g_data_len++] = 0u;
                }
            } else if (strcmp(dir, ".byte") == 0 || strcmp(dir, ".short") == 0 ||
                       strcmp(dir, ".2byte") == 0 || strcmp(dir, ".word") == 0 ||
                       strcmp(dir, ".long") == 0 || strcmp(dir, ".4byte") == 0 ||
                       strcmp(dir, ".quad") == 0) {
                uint8_t sz = (strcmp(dir, ".byte") == 0) ? 1u
                           : (strcmp(dir, ".quad") == 0) ? 8u
                           : (strcmp(dir, ".long") == 0 || strcmp(dir, ".4byte") == 0) ? 4u : 2u;
                char *items[64];
                int ni = split_ops(arg, items, 64);
                for (int k = 0; k < ni; ++k) {
                    AsmExpr ex;
                    if (!parse_expr(file_idx, items[k], &ex)) {
                        fprintf(stderr, "pic18_as_sim: %s:%u: bad data expr '%s'\n", path, lno, items[k]);
                        exit(2);
                    }
                    if (ex.kind == EXPR_IMM) {
                        uint64_t v = (uint64_t)(int64_t)ex.imm;
                        for (uint8_t b = 0u; b < sz; ++b) g_data_buf[g_data_len++] = (uint8_t)((v >> (b * 8u)) & 0xFFu);
                    } else {
                        add_data_reloc(g_data_len, sz, ex);
                        for (uint8_t b = 0u; b < sz; ++b) g_data_buf[g_data_len++] = 0u;
                    }
                }
            } else if (strcmp(dir, ".comm") == 0) {
                char *items[4];
                int ni = split_ops(arg, items, 4);
                if (ni >= 2) {
                    char u[128], lbl[128];
                    unquote_sym(items[0], u, sizeof(u));
                    scope_sym(file_idx, u, lbl, sizeof(lbl));
                    int32_t sz = 0, al = 1;
                    parse_int(items[1], &sz);
                    if (ni >= 3) parse_int(items[2], &al);
                    if (al > 1) g_data_len = align_up(g_data_len, (uint32_t)al);
                    int32_t sid = intern_sym(lbl);
                    if (!g_syms[sid].defined) {
                        g_syms[sid].defined = true;
                        g_syms[sid].is_code = false;
                        g_syms[sid].addr    = (uint16_t)(PIC18_DATA_BASE + g_data_len);
                        if (sz > 0) {
                            memset(g_data_buf + g_data_len, 0, (size_t)sz);
                            g_data_len += (uint32_t)sz;
                        }
                    }
                }
            } else if (strcmp(dir, ".set") == 0 || strcmp(dir, ".equ") == 0) {
                char *items[2];
                if (split_ops(arg, items, 2) == 2) {
                    char u[128], lbl[128];
                    unquote_sym(items[0], u, sizeof(u));
                    scope_sym(file_idx, u, lbl, sizeof(lbl));
                    int32_t v = 0;
                    if (parse_int(items[1], &v)) {
                        int32_t sid = intern_sym(lbl);
                        g_syms[sid].defined = true;
                        g_syms[sid].is_code = false;
                        g_syms[sid].addr    = (uint16_t)v;
                    } else {
                        char ru[128], rlbl[128];
                        unquote_sym(items[1], ru, sizeof(ru));
                        scope_sym(file_idx, ru, rlbl, sizeof(rlbl));
                        int32_t tid = intern_sym(rlbl);
                        int32_t sid = intern_sym(lbl);
                        g_syms[sid].alias_of = tid;
                    }
                }
            }
            continue;
        }

        /* Instruction in .text */
        if (sec != SEC_TEXT) {
            fprintf(stderr, "pic18_as_sim: %s:%u: instruction outside .text: %s\n", path, lno, s);
            exit(2);
        }
        if (cur_chunk < 0) cur_chunk = start_chunk("__anon", -1);

        char mn[32];
        char *p = s;
        size_t mi = 0u;
        while (*p && !isspace((unsigned char)*p) && mi + 1u < sizeof(mn)) {
            mn[mi++] = (char)toupper((unsigned char)*p++);
        }
        mn[mi] = '\0';
        char *rest = trim_ws(p);
        char *ops[4] = { NULL, NULL, NULL, NULL };
        int nops = split_ops(rest, ops, 4);

        Pic18Inst ins;
        memset(&ins, 0, sizeof(ins));
        ins.words    = 1u;
        ins.chunk_id = cur_chunk;
        ins.sym_id   = cur_fn_sym;

        if (strcmp(mn, "NOP") == 0) { ins.op = OP_NOP; }
        else if (strcmp(mn, "RETURN") == 0) { ins.op = OP_RETURN; }
        else if (strcmp(mn, "TRAP") == 0) { ins.op = OP_TRAP; }
        else if (strcmp(mn, "MOVLW") == 0 || strcmp(mn, "ADDLW") == 0 || strcmp(mn, "SUBLW") == 0 ||
                 strcmp(mn, "ANDLW") == 0 || strcmp(mn, "IORLW") == 0 || strcmp(mn, "XORLW") == 0 ||
                 strcmp(mn, "MULLW") == 0 || strcmp(mn, "RETLW") == 0) {
            if (nops != 1 || !parse_expr(file_idx, ops[0], &ins.expr)) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad literal op '%s'\n", path, lno, s); exit(2);
            }
            if (strcmp(mn, "MOVLW") == 0)      ins.op = OP_MOVLW;
            else if (strcmp(mn, "ADDLW") == 0) ins.op = OP_ADDLW;
            else if (strcmp(mn, "SUBLW") == 0) ins.op = OP_SUBLW;
            else if (strcmp(mn, "ANDLW") == 0) ins.op = OP_ANDLW;
            else if (strcmp(mn, "IORLW") == 0) ins.op = OP_IORLW;
            else if (strcmp(mn, "XORLW") == 0) ins.op = OP_XORLW;
            else if (strcmp(mn, "MULLW") == 0) ins.op = OP_MULLW;
            else                               ins.op = OP_RETLW;
        } else if (strcmp(mn, "MOVFF") == 0) {
            ins.op = OP_MOVFF;
            ins.words = 2u;
            if (nops != 2 || !parse_file_reg(ops[0], &ins.f) || !parse_file_reg(ops[1], &ins.fd)) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad MOVFF '%s'\n", path, lno, s); exit(2);
            }
        } else if (strcmp(mn, "LFSR") == 0) {
            ins.op = OP_LFSR;
            ins.words = 2u;
            int32_t fn = 0;
            if (nops != 2 || !parse_int(ops[0], &fn) || fn < 0 || fn > 2 ||
                !parse_expr(file_idx, ops[1], &ins.expr)) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad LFSR '%s'\n", path, lno, s); exit(2);
            }
            ins.f = (uint16_t)fn;
        } else if (strcmp(mn, "MOVWF") == 0 || strcmp(mn, "CLRF") == 0 || strcmp(mn, "SETF") == 0 ||
                   strcmp(mn, "NEGF") == 0 || strcmp(mn, "MULWF") == 0 ||
                   strcmp(mn, "CPFSEQ") == 0 || strcmp(mn, "CPFSLT") == 0 ||
                   strcmp(mn, "CPFSGT") == 0 || strcmp(mn, "TSTFSZ") == 0) {
            if (nops != 1 || !parse_file_reg(ops[0], &ins.f)) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad file op '%s'\n", path, lno, s); exit(2);
            }
            if (strcmp(mn, "MOVWF") == 0)       ins.op = OP_MOVWF;
            else if (strcmp(mn, "CLRF") == 0)   ins.op = OP_CLRF;
            else if (strcmp(mn, "SETF") == 0)   ins.op = OP_SETF;
            else if (strcmp(mn, "NEGF") == 0)   ins.op = OP_NEGF;
            else if (strcmp(mn, "MULWF") == 0)  ins.op = OP_MULWF;
            else if (strcmp(mn, "CPFSEQ") == 0) ins.op = OP_CPFSEQ;
            else if (strcmp(mn, "CPFSLT") == 0) ins.op = OP_CPFSLT;
            else if (strcmp(mn, "CPFSGT") == 0) ins.op = OP_CPFSGT;
            else                                ins.op = OP_TSTFSZ;
        } else if (strcmp(mn, "BSF") == 0 || strcmp(mn, "BCF") == 0 || strcmp(mn, "BTG") == 0 ||
                   strcmp(mn, "BTFSC") == 0 || strcmp(mn, "BTFSS") == 0) {
            int32_t b = 0;
            if (nops != 2 || !parse_file_reg(ops[0], &ins.f) || !parse_int(ops[1], &b) || b < 0 || b > 7) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad bit op '%s'\n", path, lno, s); exit(2);
            }
            ins.fd = (uint16_t)b;
            if (strcmp(mn, "BSF") == 0)        ins.op = OP_BSF;
            else if (strcmp(mn, "BCF") == 0)   ins.op = OP_BCF;
            else if (strcmp(mn, "BTG") == 0)   ins.op = OP_BTG;
            else if (strcmp(mn, "BTFSC") == 0) ins.op = OP_BTFSC;
            else                               ins.op = OP_BTFSS;
        } else if (strcmp(mn, "MOVF") == 0 || strcmp(mn, "COMF") == 0 || strcmp(mn, "INCF") == 0 ||
                   strcmp(mn, "DECF") == 0 || strcmp(mn, "ADDWF") == 0 || strcmp(mn, "ADDWFC") == 0 ||
                   strcmp(mn, "SUBWF") == 0 || strcmp(mn, "SUBWFB") == 0 || strcmp(mn, "SUBFWB") == 0 ||
                   strcmp(mn, "ANDWF") == 0 || strcmp(mn, "IORWF") == 0 || strcmp(mn, "XORWF") == 0 ||
                   strcmp(mn, "RLCF") == 0 || strcmp(mn, "RRCF") == 0 || strcmp(mn, "RLNCF") == 0 ||
                   strcmp(mn, "RRNCF") == 0 || strcmp(mn, "SWAPF") == 0 ||
                   strcmp(mn, "DECFSZ") == 0 || strcmp(mn, "INCFSZ") == 0 ||
                   strcmp(mn, "DECFSNZ") == 0 || strcmp(mn, "DCFSNZ") == 0 ||
                   strcmp(mn, "INCFSNZ") == 0 || strcmp(mn, "INFSNZ") == 0) {
            if (nops < 1 || nops > 2 || !parse_file_reg(ops[0], &ins.f)) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad f,d op '%s'\n", path, lno, s); exit(2);
            }
            ins.fd = 1u; /* default F */
            if (nops == 2) {
                if (str_eq_ci(ops[1], "W") || strcmp(ops[1], "0") == 0) ins.fd = 0u;
                else if (str_eq_ci(ops[1], "F") || strcmp(ops[1], "1") == 0) ins.fd = 1u;
                else { fprintf(stderr, "pic18_as_sim: %s:%u: bad dest '%s'\n", path, lno, ops[1]); exit(2); }
            }
            if (strcmp(mn, "MOVF") == 0)         ins.op = OP_MOVF;
            else if (strcmp(mn, "COMF") == 0)    ins.op = OP_COMF;
            else if (strcmp(mn, "INCF") == 0)    ins.op = OP_INCF;
            else if (strcmp(mn, "DECF") == 0)    ins.op = OP_DECF;
            else if (strcmp(mn, "ADDWF") == 0)   ins.op = OP_ADDWF;
            else if (strcmp(mn, "ADDWFC") == 0)  ins.op = OP_ADDWFC;
            else if (strcmp(mn, "SUBWF") == 0)   ins.op = OP_SUBWF;
            else if (strcmp(mn, "SUBWFB") == 0)  ins.op = OP_SUBWFB;
            else if (strcmp(mn, "SUBFWB") == 0)  ins.op = OP_SUBFWB;
            else if (strcmp(mn, "ANDWF") == 0)   ins.op = OP_ANDWF;
            else if (strcmp(mn, "IORWF") == 0)   ins.op = OP_IORWF;
            else if (strcmp(mn, "XORWF") == 0)   ins.op = OP_XORWF;
            else if (strcmp(mn, "RLCF") == 0)    ins.op = OP_RLCF;
            else if (strcmp(mn, "RRCF") == 0)    ins.op = OP_RRCF;
            else if (strcmp(mn, "RLNCF") == 0)   ins.op = OP_RLNCF;
            else if (strcmp(mn, "RRNCF") == 0)   ins.op = OP_RRNCF;
            else if (strcmp(mn, "SWAPF") == 0)   ins.op = OP_SWAPF;
            else if (strcmp(mn, "DECFSZ") == 0)  ins.op = OP_DECFSZ;
            else if (strcmp(mn, "INCFSZ") == 0)  ins.op = OP_INCFSZ;
            else if (strcmp(mn, "DECFSNZ") == 0 || strcmp(mn, "DCFSNZ") == 0) ins.op = OP_DECFSNZ;
            else ins.op = OP_INCFSNZ;
        } else if (strcmp(mn, "BRA") == 0 || strcmp(mn, "BZ") == 0 || strcmp(mn, "BNZ") == 0 ||
                   strcmp(mn, "BC") == 0 || strcmp(mn, "BNC") == 0 || strcmp(mn, "BN") == 0 ||
                   strcmp(mn, "BNN") == 0 || strcmp(mn, "BOV") == 0 || strcmp(mn, "BNOV") == 0 ||
                   strcmp(mn, "RCALL") == 0 || strcmp(mn, "GOTO") == 0 || strcmp(mn, "CALL") == 0) {
            if (nops != 1 || !parse_expr(file_idx, ops[0], &ins.expr)) {
                fprintf(stderr, "pic18_as_sim: %s:%u: bad branch '%s'\n", path, lno, s); exit(2);
            }
            if (strcmp(mn, "BRA") == 0)        ins.op = OP_BRA;
            else if (strcmp(mn, "BZ") == 0)    ins.op = OP_BZ;
            else if (strcmp(mn, "BNZ") == 0)   ins.op = OP_BNZ;
            else if (strcmp(mn, "BC") == 0)    ins.op = OP_BC;
            else if (strcmp(mn, "BNC") == 0)   ins.op = OP_BNC;
            else if (strcmp(mn, "BN") == 0)    ins.op = OP_BN;
            else if (strcmp(mn, "BNN") == 0)   ins.op = OP_BNN;
            else if (strcmp(mn, "BOV") == 0)   ins.op = OP_BOV;
            else if (strcmp(mn, "BNOV") == 0)  ins.op = OP_BNOV;
            else if (strcmp(mn, "RCALL") == 0) ins.op = OP_RCALL;
            else if (strcmp(mn, "GOTO") == 0)  { ins.op = OP_GOTO; ins.words = 2u; }
            else                               { ins.op = OP_CALL; ins.words = 2u; }
        } else {
            fprintf(stderr, "pic18_as_sim: %s:%u: unknown mnemonic '%s'\n", path, lno, mn);
            exit(2);
        }

        push_raw_inst(ins);
        g_chunks[cur_chunk].inst_count++;
    }
    fclose(fp);
}

/* =========================================================================
 * 6. Pass 2: Dead-Function GC, Layout & Relocation
 * ========================================================================= */

static void mark_chunk(int32_t cid) {
    if (cid < 0 || (uint32_t)cid >= g_nchunks || g_chunks[cid].live) return;
    g_chunks[cid].live = true;
    CodeChunk *ck = &g_chunks[cid];
    for (uint32_t i = 0u; i < ck->inst_count; ++i) {
        const Pic18Inst *ins = &g_raw_insts[ck->inst_start + i];
        if (ins->expr.kind != EXPR_NONE && ins->expr.kind != EXPR_IMM) {
            int32_t sid = find_sym(ins->expr.sym);
            if (sid >= 0 && g_syms[sid].defined && g_syms[sid].is_code) {
                mark_chunk(g_syms[sid].chunk_id);
            }
        }
    }
}

static uint16_t eval_expr(const AsmExpr *ex) {
    if (ex->kind == EXPR_NONE) return 0u;
    if (ex->kind == EXPR_IMM)  return (uint16_t)ex->imm;
    int32_t sid = find_sym(ex->sym);
    if (sid < 0 || !g_syms[sid].defined) {
        fprintf(stderr, "pic18_as_sim: undefined symbol '%s'\n", ex->sym);
        exit(2);
    }
    uint32_t val = (uint32_t)((int32_t)g_syms[sid].addr + ex->imm);
    if (ex->kind == EXPR_SYM_DIFF) {
        int32_t sid2 = find_sym(ex->sym2);
        if (sid2 < 0 || !g_syms[sid2].defined) {
            fprintf(stderr, "pic18_as_sim: undefined symbol '%s'\n", ex->sym2);
            exit(2);
        }
        val = (uint32_t)((int32_t)g_syms[sid].addr - (int32_t)g_syms[sid2].addr + ex->imm);
        return (uint16_t)(val & 0xFFFFu);
    }
    if (ex->kind == EXPR_LO_SYM) return (uint16_t)(val & 0xFFu);
    if (ex->kind == EXPR_HI_SYM) return (uint16_t)((val >> 8u) & 0xFFu);
    return (uint16_t)(val & 0xFFFFu);
}

static uint16_t link_all(void) {
    /* Propagate .set/.equ symbol aliases (pre-GC for chunk_id/defined). */
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        for (uint32_t s = 0u; s < g_nsyms; ++s) {
            int32_t t = g_syms[s].alias_of;
            if (t >= 0 && g_syms[t].defined) {
                g_syms[s].defined  = true;
                g_syms[s].is_code  = g_syms[t].is_code;
                g_syms[s].chunk_id = g_syms[t].chunk_id;
                g_syms[s].addr     = g_syms[t].addr;
            }
        }
    }

    int32_t start_sid = find_sym("_start");
    if (start_sid < 0 || !g_syms[start_sid].defined) {
        start_sid = find_sym("main");
    }
    if (start_sid < 0 || !g_syms[start_sid].defined) {
        fprintf(stderr, "pic18_as_sim: missing _start / main entry point\n");
        exit(2);
    }

    /* Mark reachable code chunks from _start, main, and all data relocations. */
    mark_chunk(g_syms[start_sid].chunk_id);
    int32_t main_sid = find_sym("main");
    if (main_sid >= 0 && g_syms[main_sid].defined && g_syms[main_sid].is_code) {
        mark_chunk(g_syms[main_sid].chunk_id);
    }
    for (uint32_t r = 0u; r < g_ndrelocs; ++r) {
        if (g_drelocs[r].expr.kind != EXPR_NONE && g_drelocs[r].expr.kind != EXPR_IMM) {
            int32_t sid = find_sym(g_drelocs[r].expr.sym);
            if (sid >= 0 && g_syms[sid].defined && g_syms[sid].is_code) {
                mark_chunk(g_syms[sid].chunk_id);
            }
        }
    }

    /* Lay out live chunks sequentially in program memory (starting at word 1 so 0 = NULL). */
    uint32_t *chunk_base = (uint32_t *)calloc(g_nchunks + 1u, sizeof(uint32_t));
    uint32_t *inst_pc    = (uint32_t *)calloc(g_nraw + 1u, sizeof(uint32_t));
    if (!chunk_base || !inst_pc) abort();

    uint32_t pc = 1u;
    for (uint32_t c = 0u; c < g_nchunks; ++c) {
        if (!g_chunks[c].live) continue;
        chunk_base[c] = pc;
        for (uint32_t i = 0u; i < g_chunks[c].inst_count; ++i) {
            uint32_t ridx = g_chunks[c].inst_start + i;
            inst_pc[ridx] = pc;
            pc += g_raw_insts[ridx].words;
            if (pc >= PIC18_MAX_PROG) {
                fprintf(stderr, "pic18_as_sim: program memory overflow (> 64K words)\n");
                exit(2);
            }
        }
    }
    g_prog_words = pc;

    /* Update code symbol addresses to final PCs. */
    for (uint32_t s = 0u; s < g_nsyms; ++s) {
        if (g_syms[s].alias_of >= 0) continue;
        if (g_syms[s].defined && g_syms[s].is_code && g_syms[s].chunk_id >= 0) {
            uint32_t c = (uint32_t)g_syms[s].chunk_id;
            if (!g_chunks[c].live) continue;
            uint32_t off = g_syms[s].addr;
            if (off < g_chunks[c].inst_count) {
                g_syms[s].addr = (uint16_t)inst_pc[g_chunks[c].inst_start + off];
            } else {
                /* Label at end of chunk */
                uint32_t end_pc = chunk_base[c];
                for (uint32_t i = 0u; i < g_chunks[c].inst_count; ++i) {
                    end_pc += g_raw_insts[g_chunks[c].inst_start + i].words;
                }
                g_syms[s].addr = (uint16_t)end_pc;
            }
        }
    }
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        for (uint32_t s = 0u; s < g_nsyms; ++s) {
            int32_t t = g_syms[s].alias_of;
            if (t >= 0 && g_syms[t].defined) g_syms[s].addr = g_syms[t].addr;
        }
    }

    /* Resolve instructions into g_prog[]. */
    memset(g_prog, 0, sizeof(g_prog));
    for (uint32_t c = 0u; c < g_nchunks; ++c) {
        if (!g_chunks[c].live) continue;
        for (uint32_t i = 0u; i < g_chunks[c].inst_count; ++i) {
            uint32_t ridx = g_chunks[c].inst_start + i;
            Pic18Inst ins = g_raw_insts[ridx];
            if (ins.expr.kind != EXPR_NONE) {
                ins.imm = eval_expr(&ins.expr);
            }
            g_prog[inst_pc[ridx]] = ins;
        }
    }

    /* Resolve data relocations. */
    for (uint32_t r = 0u; r < g_ndrelocs; ++r) {
        uint16_t val = eval_expr(&g_drelocs[r].expr);
        uint32_t off = g_drelocs[r].data_off;
        if (g_drelocs[r].size == 1u) {
            g_data_buf[off] = (uint8_t)(val & 0xFFu);
        } else if (g_drelocs[r].size == 2u) {
            g_data_buf[off]      = (uint8_t)(val & 0xFFu);
            g_data_buf[off + 1u] = (uint8_t)((val >> 8u) & 0xFFu);
        } else {
            uint8_t ext = (g_drelocs[r].expr.kind == EXPR_SYM_DIFF && (val & 0x8000u)) ? 0xFFu : 0x00u;
            g_data_buf[off]      = (uint8_t)(val & 0xFFu);
            g_data_buf[off + 1u] = (uint8_t)((val >> 8u) & 0xFFu);
            g_data_buf[off + 2u] = ext;
            g_data_buf[off + 3u] = ext;
        }
    }

    free(chunk_base);
    free(inst_pc);
    return g_syms[start_sid].addr;
}

/* =========================================================================
 * 7. Exact Microchip PIC18 Execution Engine (DS39631E Table 24-2)
 * ========================================================================= */

static uint8_t  g_ram[PIC18_MAX_RAM];
static uint8_t  g_wreg = 0u;
static uint8_t  g_status = 0u;
static uint8_t  g_prodl = 0u, g_prodh = 0u;
static uint8_t  g_pclath = 0u;
static uint16_t g_fsr[3] = { 0u, PIC18_STACK_TOP, 0u };
static uint16_t g_pc = 0u;
static uint16_t g_hw_stk[PIC18_HW_STK_MAX];
static uint32_t g_hw_sp = 0u;
static bool     g_pcl_written = false;
static bool     g_show_cycles = false;
static uint64_t g_total_tcy = 0u;
static uint64_t g_total_insts = 0u;

static void dump_cycles(void) {
    if (!g_show_cycles) return;
    fprintf(stderr, "=== PIC18 Exact TCY Cycle Profile ===\n");
    for (uint32_t i = 0u; i < g_nsyms; ++i) {
        if (g_syms[i].cycles > 0u) {
            fprintf(stderr, "  %-28s %12llu TCY  (calls=%llu)\n",
                    g_syms[i].name,
                    (unsigned long long)g_syms[i].cycles,
                    (unsigned long long)g_syms[i].calls);
        }
    }
    fprintf(stderr, "  %-28s %12llu TCY  (insts=%llu)\n",
            "TOTAL",
            (unsigned long long)g_total_tcy,
            (unsigned long long)g_total_insts);
}

static uint8_t read_file(uint16_t addr) {
    switch (addr) {
        case SFR_STATUS:   return g_status;
        case SFR_WREG:     return g_wreg;
        case SFR_PRODL:    return g_prodl;
        case SFR_PRODH:    return g_prodh;
        case SFR_PCL:      return (uint8_t)(g_pc & 0xFFu);
        case SFR_PCLATH:   return g_pclath;
        case SFR_STKPTR:   return (uint8_t)(g_hw_sp & 0xFFu);
        case SFR_TOSL:     return (g_hw_sp > 0u) ? (uint8_t)(g_hw_stk[g_hw_sp - 1u] & 0xFFu) : 0u;
        case SFR_TOSH:     return (g_hw_sp > 0u) ? (uint8_t)((g_hw_stk[g_hw_sp - 1u] >> 8u) & 0xFFu) : 0u;
        case SFR_FSR0L:    return (uint8_t)(g_fsr[0] & 0xFFu);
        case SFR_FSR0H:    return (uint8_t)((g_fsr[0] >> 8u) & 0xFFu);
        case SFR_FSR1L:    return (uint8_t)(g_fsr[1] & 0xFFu);
        case SFR_FSR1H:    return (uint8_t)((g_fsr[1] >> 8u) & 0xFFu);
        case SFR_FSR2L:    return (uint8_t)(g_fsr[2] & 0xFFu);
        case SFR_FSR2H:    return (uint8_t)((g_fsr[2] >> 8u) & 0xFFu);
        case SFR_INDF0:    return g_ram[g_fsr[0]];
        case SFR_POSTINC0: { uint8_t v = g_ram[g_fsr[0]]; g_fsr[0]++; return v; }
        case SFR_POSTDEC0: { uint8_t v = g_ram[g_fsr[0]]; g_fsr[0]--; return v; }
        case SFR_PREINC0:  { g_fsr[0]++; return g_ram[g_fsr[0]]; }
        case SFR_PLUSW0:   return g_ram[(uint16_t)(g_fsr[0] + (int16_t)(int8_t)g_wreg)];
        case SFR_INDF1:    return g_ram[g_fsr[1]];
        case SFR_POSTINC1: { uint8_t v = g_ram[g_fsr[1]]; g_fsr[1]++; return v; }
        case SFR_POSTDEC1: { uint8_t v = g_ram[g_fsr[1]]; g_fsr[1]--; return v; }
        case SFR_PREINC1:  { g_fsr[1]++; return g_ram[g_fsr[1]]; }
        case SFR_PLUSW1:   return g_ram[(uint16_t)(g_fsr[1] + (int16_t)(int8_t)g_wreg)];
        case SFR_INDF2:    return g_ram[g_fsr[2]];
        case SFR_POSTINC2: { uint8_t v = g_ram[g_fsr[2]]; g_fsr[2]++; return v; }
        case SFR_POSTDEC2: { uint8_t v = g_ram[g_fsr[2]]; g_fsr[2]--; return v; }
        case SFR_PREINC2:  { g_fsr[2]++; return g_ram[g_fsr[2]]; }
        case SFR_PLUSW2:   return g_ram[(uint16_t)(g_fsr[2] + (int16_t)(int8_t)g_wreg)];
        default:           return g_ram[addr];
    }
}

static void write_file(uint16_t addr, uint8_t v) {
    switch (addr) {
        case SFR_MMIO_PUTC:
            fputc((int)v, stdout);
            fflush(stdout);
            return;
        case SFR_MMIO_EXIT:
            fflush(stdout);
            dump_cycles();
            exit((int)v);
        case SFR_STATUS:   g_status = v & 0x1Fu; return;
        case SFR_WREG:     g_wreg = v; return;
        case SFR_PRODL:    g_prodl = v; return;
        case SFR_PRODH:    g_prodh = v; return;
        case SFR_PCLATH:   g_pclath = v; return;
        case SFR_PCL:
            g_pc = (uint16_t)(((uint16_t)g_pclath << 8u) | v);
            g_pcl_written = true;
            return;
        case SFR_STKPTR:
            g_hw_sp = (uint32_t)v;
            if (g_hw_sp > PIC18_HW_STK_MAX) g_hw_sp = PIC18_HW_STK_MAX;
            return;
        case SFR_TOSL:
            if (g_hw_sp > 0u) g_hw_stk[g_hw_sp - 1u] = (uint16_t)((g_hw_stk[g_hw_sp - 1u] & 0xFF00u) | v);
            return;
        case SFR_TOSH:
            if (g_hw_sp > 0u) g_hw_stk[g_hw_sp - 1u] = (uint16_t)((g_hw_stk[g_hw_sp - 1u] & 0x00FFu) | ((uint16_t)v << 8u));
            return;
        case SFR_FSR0L:    g_fsr[0] = (uint16_t)((g_fsr[0] & 0xFF00u) | v); return;
        case SFR_FSR0H:    g_fsr[0] = (uint16_t)((g_fsr[0] & 0x00FFu) | ((uint16_t)v << 8u)); return;
        case SFR_FSR1L:    g_fsr[1] = (uint16_t)((g_fsr[1] & 0xFF00u) | v); return;
        case SFR_FSR1H:    g_fsr[1] = (uint16_t)((g_fsr[1] & 0x00FFu) | ((uint16_t)v << 8u)); return;
        case SFR_FSR2L:    g_fsr[2] = (uint16_t)((g_fsr[2] & 0xFF00u) | v); return;
        case SFR_FSR2H:    g_fsr[2] = (uint16_t)((g_fsr[2] & 0x00FFu) | ((uint16_t)v << 8u)); return;
        case SFR_INDF0:    g_ram[g_fsr[0]] = v; return;
        case SFR_POSTINC0: g_ram[g_fsr[0]] = v; g_fsr[0]++; return;
        case SFR_POSTDEC0: g_ram[g_fsr[0]] = v; g_fsr[0]--; return;
        case SFR_PREINC0:  g_fsr[0]++; g_ram[g_fsr[0]] = v; return;
        case SFR_PLUSW0:   g_ram[(uint16_t)(g_fsr[0] + (int16_t)(int8_t)g_wreg)] = v; return;
        case SFR_INDF1:    g_ram[g_fsr[1]] = v; return;
        case SFR_POSTINC1: g_ram[g_fsr[1]] = v; g_fsr[1]++; return;
        case SFR_POSTDEC1: g_ram[g_fsr[1]] = v; g_fsr[1]--; return;
        case SFR_PREINC1:  g_fsr[1]++; g_ram[g_fsr[1]] = v; return;
        case SFR_PLUSW1:   g_ram[(uint16_t)(g_fsr[1] + (int16_t)(int8_t)g_wreg)] = v; return;
        case SFR_INDF2:    g_ram[g_fsr[2]] = v; return;
        case SFR_POSTINC2: g_ram[g_fsr[2]] = v; g_fsr[2]++; return;
        case SFR_POSTDEC2: g_ram[g_fsr[2]] = v; g_fsr[2]--; return;
        case SFR_PREINC2:  g_fsr[2]++; g_ram[g_fsr[2]] = v; return;
        case SFR_PLUSW2:   g_ram[(uint16_t)(g_fsr[2] + (int16_t)(int8_t)g_wreg)] = v; return;
        default:
            g_ram[addr] = v;
            return;
    }
}

static void set_zn(uint8_t r) {
    g_status &= (uint8_t)~(ST_Z | ST_N);
    if (r == 0u) g_status |= ST_Z;
    if (r & 0x80u) g_status |= ST_N;
}

static uint8_t do_add8(uint8_t a, uint8_t b, uint8_t cin) {
    uint16_t u = (uint16_t)a + (uint16_t)b + (uint16_t)cin;
    uint8_t  r = (uint8_t)(u & 0xFFu);
    int      s = (int)(int8_t)a + (int)(int8_t)b + (int)cin;
    g_status = 0u;
    if (u > 0xFFu) g_status |= ST_C;
    if (((a & 0x0Fu) + (b & 0x0Fu) + cin) > 0x0Fu) g_status |= ST_DC;
    if (r == 0u) g_status |= ST_Z;
    if (r & 0x80u) g_status |= ST_N;
    if (s < -128 || s > 127) g_status |= ST_OV;
    return r;
}

static uint8_t do_sub8(uint8_t a, uint8_t b, uint8_t borrow) {
    int     u = (int)a - (int)b - (int)borrow;
    uint8_t r = (uint8_t)(u & 0xFF);
    int     s = (int)(int8_t)a - (int)(int8_t)b - (int)borrow;
    g_status = 0u;
    if (u >= 0) g_status |= ST_C; /* PIC C = NOT-borrow */
    if (((int)(a & 0x0Fu) - (int)(b & 0x0Fu) - (int)borrow) >= 0) g_status |= ST_DC;
    if (r == 0u) g_status |= ST_Z;
    if (r & 0x80u) g_status |= ST_N;
    if (s < -128 || s > 127) g_status |= ST_OV;
    return r;
}

static uint64_t do_skip(void) {
    uint8_t nw = g_prog[g_pc].words;
    if (nw == 0u) nw = 1u;
    g_pc = (uint16_t)(g_pc + nw);
    return (nw >= 2u) ? 3u : 2u; /* DS39631E: 2 TCY over 1-word, 3 TCY over 2-word */
}

static int run_sim(uint16_t entry_pc, uint64_t max_steps) {
    memset(g_ram, 0, sizeof(g_ram));
    memcpy(g_ram + PIC18_DATA_BASE, g_data_buf, g_data_len);
    g_wreg = 0u; g_status = 0u; g_prodl = 0u; g_prodh = 0u; g_pclath = 0u;
    g_fsr[0] = 0u; g_fsr[1] = PIC18_STACK_TOP; g_fsr[2] = 0u;
    g_pc = entry_pc;
    g_hw_sp = 0u;
    g_total_tcy = 0u;
    g_total_insts = 0u;

    for (uint64_t step = 0u; step < max_steps; ++step) {
        if (g_pc == 0u || g_pc >= g_prog_words) {
            fprintf(stderr, "pic18_as_sim: PC=0x%04x out of range (max 0x%04x)\n", g_pc, g_prog_words);
            return 132;
        }
        const Pic18Inst *ins = &g_prog[g_pc];
        int32_t owner_sym = ins->sym_id;
        g_pc = (uint16_t)(g_pc + ins->words);
        g_pcl_written = false;
        uint64_t tcy = 1u;

        switch (ins->op) {
            case OP_NOP:
                break;
            case OP_TRAP:
                fflush(stdout);
                dump_cycles();
                return 132;
            case OP_MOVLW:
                g_wreg = (uint8_t)(ins->imm & 0xFFu);
                break;
            case OP_MOVWF:
                write_file(ins->f, g_wreg);
                break;
            case OP_MOVF: {
                uint8_t v = read_file(ins->f);
                set_zn(v);
                if (ins->fd) write_file(ins->f, v); else g_wreg = v;
                break;
            }
            case OP_MOVFF: {
                uint8_t v = read_file(ins->f);
                write_file(ins->fd, v);
                tcy = 2u;
                break;
            }
            case OP_LFSR:
                g_fsr[ins->f] = ins->imm;
                tcy = 2u;
                break;
            case OP_CLRF:
                write_file(ins->f, 0u);
                g_status |= ST_Z;
                break;
            case OP_SETF:
                write_file(ins->f, 0xFFu);
                break;
            case OP_COMF: {
                uint8_t r = (uint8_t)~read_file(ins->f);
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_NEGF: {
                uint8_t v = read_file(ins->f);
                uint8_t r = do_sub8(0u, v, 0u);
                write_file(ins->f, r);
                break;
            }
            case OP_INCF: {
                uint8_t r = do_add8(read_file(ins->f), 1u, 0u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_DECF: {
                uint8_t r = do_sub8(read_file(ins->f), 1u, 0u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_ADDWF: {
                uint8_t r = do_add8(read_file(ins->f), g_wreg, 0u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_ADDWFC: {
                uint8_t cin = (g_status & ST_C) ? 1u : 0u;
                uint8_t r = do_add8(read_file(ins->f), g_wreg, cin);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_SUBWF: {
                uint8_t r = do_sub8(read_file(ins->f), g_wreg, 0u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_SUBWFB: {
                uint8_t bor = (g_status & ST_C) ? 0u : 1u;
                uint8_t r = do_sub8(read_file(ins->f), g_wreg, bor);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_SUBFWB: {
                uint8_t bor = (g_status & ST_C) ? 0u : 1u;
                uint8_t r = do_sub8(g_wreg, read_file(ins->f), bor);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_ADDLW:
                g_wreg = do_add8(g_wreg, (uint8_t)(ins->imm & 0xFFu), 0u);
                break;
            case OP_SUBLW:
                g_wreg = do_sub8((uint8_t)(ins->imm & 0xFFu), g_wreg, 0u);
                break;
            case OP_ANDWF: {
                uint8_t r = read_file(ins->f) & g_wreg;
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_ANDLW:
                g_wreg &= (uint8_t)(ins->imm & 0xFFu);
                set_zn(g_wreg);
                break;
            case OP_IORWF: {
                uint8_t r = read_file(ins->f) | g_wreg;
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_IORLW:
                g_wreg |= (uint8_t)(ins->imm & 0xFFu);
                set_zn(g_wreg);
                break;
            case OP_XORWF: {
                uint8_t r = read_file(ins->f) ^ g_wreg;
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_XORLW:
                g_wreg ^= (uint8_t)(ins->imm & 0xFFu);
                set_zn(g_wreg);
                break;
            case OP_RLCF: {
                uint8_t v = read_file(ins->f);
                uint8_t oldc = (g_status & ST_C) ? 1u : 0u;
                uint8_t newc = (v >> 7u) & 1u;
                uint8_t r = (uint8_t)((v << 1u) | oldc);
                g_status &= (uint8_t)~ST_C;
                if (newc) g_status |= ST_C;
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_RRCF: {
                uint8_t v = read_file(ins->f);
                uint8_t oldc = (g_status & ST_C) ? 1u : 0u;
                uint8_t newc = v & 1u;
                uint8_t r = (uint8_t)((v >> 1u) | (oldc << 7u));
                g_status &= (uint8_t)~ST_C;
                if (newc) g_status |= ST_C;
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_RLNCF: {
                uint8_t v = read_file(ins->f);
                uint8_t r = (uint8_t)((v << 1u) | (v >> 7u));
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_RRNCF: {
                uint8_t v = read_file(ins->f);
                uint8_t r = (uint8_t)((v >> 1u) | (v << 7u));
                set_zn(r);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_SWAPF: {
                uint8_t v = read_file(ins->f);
                uint8_t r = (uint8_t)(((v & 0x0Fu) << 4u) | ((v >> 4u) & 0x0Fu));
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                break;
            }
            case OP_BSF:
                write_file(ins->f, (uint8_t)(read_file(ins->f) | (1u << ins->fd)));
                break;
            case OP_BCF:
                write_file(ins->f, (uint8_t)(read_file(ins->f) & ~(1u << ins->fd)));
                break;
            case OP_BTG:
                write_file(ins->f, (uint8_t)(read_file(ins->f) ^ (1u << ins->fd)));
                break;
            case OP_MULWF: {
                uint16_t p = (uint16_t)g_wreg * (uint16_t)read_file(ins->f);
                g_prodl = (uint8_t)(p & 0xFFu);
                g_prodh = (uint8_t)((p >> 8u) & 0xFFu);
                break;
            }
            case OP_MULLW: {
                uint16_t p = (uint16_t)g_wreg * (uint16_t)(ins->imm & 0xFFu);
                g_prodl = (uint8_t)(p & 0xFFu);
                g_prodh = (uint8_t)((p >> 8u) & 0xFFu);
                break;
            }
            case OP_BTFSC:
                if (((read_file(ins->f) >> ins->fd) & 1u) == 0u) tcy = do_skip();
                break;
            case OP_BTFSS:
                if (((read_file(ins->f) >> ins->fd) & 1u) != 0u) tcy = do_skip();
                break;
            case OP_CPFSEQ:
                if (read_file(ins->f) == g_wreg) tcy = do_skip();
                break;
            case OP_CPFSLT:
                if (read_file(ins->f) < g_wreg) tcy = do_skip();
                break;
            case OP_CPFSGT:
                if (read_file(ins->f) > g_wreg) tcy = do_skip();
                break;
            case OP_TSTFSZ:
                if (read_file(ins->f) == 0u) tcy = do_skip();
                break;
            case OP_DECFSZ: {
                uint8_t r = (uint8_t)(read_file(ins->f) - 1u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                if (r == 0u) tcy = do_skip();
                break;
            }
            case OP_INCFSZ: {
                uint8_t r = (uint8_t)(read_file(ins->f) + 1u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                if (r == 0u) tcy = do_skip();
                break;
            }
            case OP_DECFSNZ: {
                uint8_t r = (uint8_t)(read_file(ins->f) - 1u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                if (r != 0u) tcy = do_skip();
                break;
            }
            case OP_INCFSNZ: {
                uint8_t r = (uint8_t)(read_file(ins->f) + 1u);
                if (ins->fd) write_file(ins->f, r); else g_wreg = r;
                if (r != 0u) tcy = do_skip();
                break;
            }
            case OP_BRA:
            case OP_GOTO:
                g_pc = ins->imm;
                tcy = 2u;
                break;
            case OP_BZ:   if (g_status & ST_Z)  { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BNZ:  if (!(g_status & ST_Z)) { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BC:   if (g_status & ST_C)  { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BNC:  if (!(g_status & ST_C)) { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BN:   if (g_status & ST_N)  { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BNN:  if (!(g_status & ST_N)) { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BOV:  if (g_status & ST_OV) { g_pc = ins->imm; tcy = 2u; } break;
            case OP_BNOV: if (!(g_status & ST_OV)) { g_pc = ins->imm; tcy = 2u; } break;
            case OP_CALL:
            case OP_RCALL:
                if (g_hw_sp >= PIC18_HW_STK_MAX) {
                    fprintf(stderr, "pic18_as_sim: hardware return stack overflow\n");
                    return 132;
                }
                g_hw_stk[g_hw_sp++] = g_pc;
                g_pc = ins->imm;
                if (g_pc < g_prog_words && g_prog[g_pc].sym_id >= 0) {
                    g_syms[g_prog[g_pc].sym_id].calls++;
                }
                tcy = 2u;
                break;
            case OP_RETURN:
                if (g_hw_sp == 0u) {
                    fflush(stdout);
                    dump_cycles();
                    return (int)g_ram[0];
                }
                g_pc = g_hw_stk[--g_hw_sp];
                tcy = 2u;
                break;
            case OP_RETLW:
                g_wreg = (uint8_t)(ins->imm & 0xFFu);
                if (g_hw_sp == 0u) {
                    fflush(stdout);
                    dump_cycles();
                    return (int)g_wreg;
                }
                g_pc = g_hw_stk[--g_hw_sp];
                tcy = 2u;
                break;
        }

        if (g_pcl_written && tcy < 2u) tcy = 2u;
        g_total_tcy += tcy;
        g_total_insts++;
        if (owner_sym >= 0) g_syms[owner_sym].cycles += tcy;
    }

    fprintf(stderr, "pic18_as_sim: step limit reached (%llu)\n", (unsigned long long)max_steps);
    dump_cycles();
    return 124;
}

int main(int argc, char **argv) {
    uint64_t max_steps = UINT64_C(200000000);
    int nfiles = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--cycles") == 0) {
            g_show_cycles = true;
        } else if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 0);
        } else {
            parse_file(nfiles++, argv[i]);
        }
    }
    if (nfiles == 0) {
        fprintf(stderr, "usage: pic18_as_sim [--cycles] [--max-steps N] <file1.S> ...\n");
        return 2;
    }
    uint16_t entry = link_all();
    return run_sim(entry, max_steps);
}
