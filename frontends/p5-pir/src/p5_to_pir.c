/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * p5_to_pir: Pascal-P5 intermediate code (.p5) -> PIR v1.0.0 HIR compiler.
 * Strict C99, zero external dependencies beyond libc.
 *
 * Translates P5 procedures into native SSA PIR v1.0.0 HIR procedures with:
 *   - Native stack frames and static link chains (nested procedures & recursion)
 *   - Native PIR arithmetic, floating-point, branches, and switch.i64 case tables
 *   - Native indirect calls (call_indirect) for procedural/functional parameters
 *   - PIR structured exceptions (invoke / resume) for interprocedural gotos (ipj)
 *   - Full ISO/IEC 7185 runtime checks (disableable with --no-checks)
 *   - Target-portable PIR emission (--target=<triple>)
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p5_to_pir.h"

/* ========================================================================= */
/* Data Structures                                                           */
/* ========================================================================= */

typedef enum {
    OP_INVALID = 0,
    /* Labels & procedure markers */
    OP_LABEL,
    OP_ENTS, OP_ENTE,
    OP_RETP, OP_RETI, OP_RETR, OP_RETB, OP_RETC, OP_RETA, OP_RETX,
    /* Direct local/uplevel loads */
    OP_LODI, OP_LODA, OP_LODR, OP_LODS, OP_LODB, OP_LODC, OP_LODX,
    /* Global loads */
    OP_LDOI, OP_LDOA, OP_LDOR, OP_LDOS, OP_LDOB, OP_LDOC, OP_LDOX,
    /* Direct local/uplevel stores */
    OP_STRI, OP_STRA, OP_STRR, OP_STRS, OP_STRB, OP_STRC, OP_STRX,
    /* Global stores */
    OP_SROI, OP_SROA, OP_SROR, OP_SROS, OP_SROB, OP_SROC, OP_SROX,
    /* Address loads */
    OP_LDA, OP_LAO, OP_LCA,
    /* Indirect loads & stores */
    OP_INDI, OP_INDA, OP_INDR, OP_INDS, OP_INDB, OP_INDC, OP_INDX,
    OP_STOI, OP_STOA, OP_STOR, OP_STOS, OP_STOB, OP_STOC, OP_STOX,
    /* Constants */
    OP_LDCI, OP_LDCR, OP_LDCN, OP_LDCB, OP_LDCC, OP_LDCS,
    /* Arithmetic & logic */
    OP_ADI, OP_ADR, OP_SBI, OP_SBR, OP_MPI, OP_MPR, OP_DVI, OP_DVR, OP_MOD,
    OP_NGI, OP_NGR, OP_ABI, OP_ABR, OP_SQI, OP_SQR,
    OP_FLT, OP_FLO, OP_TRC, OP_RND,
    OP_ODD, OP_AND, OP_IOR, OP_NOT,
    OP_INCI, OP_INCA, OP_INCB, OP_INCC, OP_INCX,
    OP_DECI, OP_DECB, OP_DECC, OP_DECX,
    OP_ORD, OP_ORDI, OP_ORDB, OP_ORDC, OP_ORDX, OP_CHR,
    /* Indexing & memory */
    OP_IXA, OP_MOV, OP_PCK, OP_UPK,
    /* Sets */
    OP_SGS, OP_RGS, OP_UNI, OP_INT, OP_DIF, OP_INN,
    /* Comparisons */
    OP_EQUA, OP_EQUI, OP_EQUR, OP_EQUB, OP_EQUC, OP_EQUS, OP_EQUM,
    OP_NEQA, OP_NEQI, OP_NEQR, OP_NEQB, OP_NEQC, OP_NEQS, OP_NEQM,
    OP_GEQI, OP_GEQR, OP_GEQB, OP_GEQC, OP_GEQS, OP_GEQM,
    OP_GRTI, OP_GRTR, OP_GRTB, OP_GRTC, OP_GRTS, OP_GRTM,
    OP_LEQI, OP_LEQR, OP_LEQB, OP_LEQC, OP_LEQS, OP_LEQM,
    OP_LESI, OP_LESR, OP_LESB, OP_LESC, OP_LESS, OP_LESM,
    /* Control flow */
    OP_UJP, OP_FJP, OP_TJP, OP_XJP, OP_UJC, OP_IPJ, OP_STP,
    /* Calls & procedural parameters */
    OP_MST, OP_CUP, OP_CIP, OP_LPA, OP_LIP, OP_CSP,
    /* Stack helpers */
    OP_DMP, OP_SWP,
    OP_DUPI, OP_DUPA, OP_DUPR, OP_DUPS, OP_DUPB, OP_DUPC,
    /* Runtime checks & debug */
    OP_CHKI, OP_CHKA, OP_CKLA, OP_CHKS, OP_CHKB, OP_CHKC, OP_CHKX,
    OP_CKS, OP_CKVI, OP_CKVX, OP_CKVB, OP_CKVC, OP_CKE,
    OP_CTA, OP_CTP,
    OP_IVTI, OP_IVTX, OP_IVTB, OP_IVTC,
    OP_CVBI, OP_CVBX, OP_CVBB, OP_CVBC,
    OP_INV, OP_VBS, OP_VBE, OP_WBS, OP_WBE
} P5Op;

typedef enum {
    RET_VOID = 0,
    RET_I64,
    RET_F64,
    RET_PTR
} RetKind;

typedef struct {
    P5Op op;
    int64_t p;
    int64_t q;
    int64_t q1;
    int64_t lbl;
    double rval;
    uint64_t set_words[4];
    int32_t str_id;     /* index into Module.strings */
    char csp_name[8];
    int32_t src_line;
    bool in_xjp_table;
} Inst;

typedef struct {
    uint8_t *data;
    int64_t len;
} StrConst;

typedef struct {
    int64_t label;
    int64_t *vals;
    size_t count;
} VTab;

typedef struct {
    int64_t entry_label;
    int64_t frame_neg;
    RetKind ret_kind;
    size_t start_idx;
    size_t end_idx;
    bool has_ipj_target;
    int64_t *ipj_labels;
    size_t n_ipj_labels;
    int64_t max_call_args;
    int64_t max_in_args;
    bool addr_taken;
    bool has_child_sl;
    int64_t min_lda0_off;
    bool uses_sets;
    bool uses_tags;
    bool uses_calls;
} ProcInfo;

typedef struct {
    int64_t *const_vals;
    bool *const_set;
    int32_t *code_inst; /* instruction index for label, -1 if unset */
    int32_t *label_proc; /* owning proc index for code label, -1 if unset */
    size_t cap;
} LabelMap;

typedef struct {
    Inst *insts;
    size_t n_insts;
    size_t cap_insts;

    Inst *main_insts;
    size_t n_main_insts;
    size_t cap_main_insts;

    StrConst *strings;
    size_t n_strings;
    size_t cap_strings;

    VTab *vtabs;
    size_t n_vtabs;
    size_t cap_vtabs;

    uint64_t (*set_consts)[4];
    size_t n_set_consts;
    size_t cap_set_consts;

    ProcInfo *procs;
    size_t n_procs;
    size_t cap_procs;

    LabelMap labels;
    int64_t gbsiz;
    int64_t main_entry_label;
    int64_t faults;
    bool has_any_ipj;
} P5Module;

static void die(const char *msg) {
    fprintf(stderr, "p5_to_pir: error: %s\n", msg);
    exit(1);
}

static void *xmalloc(size_t sz) {
    void *p = malloc(sz ? sz : 1);
    if (!p) die("out of memory");
    return p;
}

static void *xrealloc(void *ptr, size_t sz) {
    void *p = realloc(ptr, sz ? sz : 1);
    if (!p) die("out of memory");
    return p;
}

static void label_ensure(LabelMap *lm, int64_t lbl) {
    if (lbl < 0) die("negative label number");
    size_t need = (size_t)lbl + 1;
    if (need <= lm->cap) return;
    size_t ncap = lm->cap ? lm->cap : 1024;
    while (ncap < need) ncap *= 2;
    lm->const_vals = (int64_t *)xrealloc(lm->const_vals, ncap * sizeof(int64_t));
    lm->const_set  = (bool *)xrealloc(lm->const_set, ncap * sizeof(bool));
    lm->code_inst  = (int32_t *)xrealloc(lm->code_inst, ncap * sizeof(int32_t));
    lm->label_proc = (int32_t *)xrealloc(lm->label_proc, ncap * sizeof(int32_t));
    for (size_t i = lm->cap; i < ncap; i++) {
        lm->const_vals[i] = 0;
        lm->const_set[i] = false;
        lm->code_inst[i] = -1;
        lm->label_proc[i] = -1;
    }
    lm->cap = ncap;
}

static Inst *push_inst(Inst **arr, size_t *n, size_t *cap) {
    if (*n >= *cap) {
        *cap = *cap ? (*cap * 2) : 1024;
        *arr = (Inst *)xrealloc(*arr, *cap * sizeof(Inst));
    }
    Inst *in = &(*arr)[(*n)++];
    memset(in, 0, sizeof(*in));
    in->str_id = -1;
    return in;
}

static int32_t add_string_const(P5Module *m, const uint8_t *data, int64_t len) {
    if (m->n_strings >= m->cap_strings) {
        m->cap_strings = m->cap_strings ? (m->cap_strings * 2) : 128;
        m->strings = (StrConst *)xrealloc(m->strings, m->cap_strings * sizeof(StrConst));
    }
    int32_t id = (int32_t)m->n_strings++;
    m->strings[id].data = (uint8_t *)xmalloc((size_t)(len > 0 ? len : 1));
    if (len > 0) memcpy(m->strings[id].data, data, (size_t)len);
    m->strings[id].len = len;
    return id;
}

static int32_t add_set_const(P5Module *m, const uint64_t w[4]) {
    for (size_t i = 0; i < m->n_set_consts; i++) {
        if (memcmp(m->set_consts[i], w, 32) == 0) return (int32_t)i;
    }
    if (m->n_set_consts >= m->cap_set_consts) {
        m->cap_set_consts = m->cap_set_consts ? (m->cap_set_consts * 2) : 64;
        m->set_consts = (uint64_t (*)[4])xrealloc(m->set_consts, m->cap_set_consts * sizeof(*m->set_consts));
    }
    int32_t id = (int32_t)m->n_set_consts++;
    memcpy(m->set_consts[id], w, 32);
    return id;
}

/* ========================================================================= */
/* P5-IR Parser                                                              */
/* ========================================================================= */

typedef struct {
    const char *name;
    P5Op op;
} OpName;

static const OpName k_op_names[] = {
    {"ents", OP_ENTS}, {"ente", OP_ENTE},
    {"retp", OP_RETP}, {"reti", OP_RETI}, {"retr", OP_RETR},
    {"retb", OP_RETB}, {"retc", OP_RETC}, {"reta", OP_RETA}, {"retx", OP_RETX},
    {"lodi", OP_LODI}, {"loda", OP_LODA}, {"lodr", OP_LODR},
    {"lods", OP_LODS}, {"lodb", OP_LODB}, {"lodc", OP_LODC}, {"lodx", OP_LODX},
    {"ldoi", OP_LDOI}, {"ldoa", OP_LDOA}, {"ldor", OP_LDOR},
    {"ldos", OP_LDOS}, {"ldob", OP_LDOB}, {"ldoc", OP_LDOC}, {"ldox", OP_LDOX},
    {"stri", OP_STRI}, {"stra", OP_STRA}, {"strr", OP_STRR},
    {"strs", OP_STRS}, {"strb", OP_STRB}, {"strc", OP_STRC}, {"strx", OP_STRX},
    {"sroi", OP_SROI}, {"sroa", OP_SROA}, {"sror", OP_SROR},
    {"sros", OP_SROS}, {"srob", OP_SROB}, {"sroc", OP_SROC}, {"srox", OP_SROX},
    {"lda",  OP_LDA},  {"lao",  OP_LAO},  {"lca",  OP_LCA},
    {"indi", OP_INDI}, {"inda", OP_INDA}, {"indr", OP_INDR},
    {"inds", OP_INDS}, {"indb", OP_INDB}, {"indc", OP_INDC}, {"indx", OP_INDX},
    {"stoi", OP_STOI}, {"stoa", OP_STOA}, {"stor", OP_STOR},
    {"stos", OP_STOS}, {"stob", OP_STOB}, {"stoc", OP_STOC}, {"stox", OP_STOX},
    {"ldci", OP_LDCI}, {"ldcr", OP_LDCR}, {"ldcn", OP_LDCN},
    {"ldcb", OP_LDCB}, {"ldcc", OP_LDCC}, {"ldcs", OP_LDCS},
    {"adi",  OP_ADI},  {"adr",  OP_ADR},  {"sbi",  OP_SBI},  {"sbr",  OP_SBR},
    {"mpi",  OP_MPI},  {"mpr",  OP_MPR},  {"dvi",  OP_DVI},  {"dvr",  OP_DVR},
    {"mod",  OP_MOD},  {"ngi",  OP_NGI},  {"ngr",  OP_NGR},
    {"abi",  OP_ABI},  {"abr",  OP_ABR},  {"sqi",  OP_SQI},  {"sqr",  OP_SQR},
    {"flt",  OP_FLT},  {"flo",  OP_FLO},  {"trc",  OP_TRC},  {"rnd",  OP_RND},
    {"odd",  OP_ODD},  {"and",  OP_AND},  {"ior",  OP_IOR},  {"not",  OP_NOT},
    {"inci", OP_INCI}, {"inca", OP_INCA}, {"incb", OP_INCB}, {"incc", OP_INCC}, {"incx", OP_INCX},
    {"deci", OP_DECI}, {"decb", OP_DECB}, {"decc", OP_DECC}, {"decx", OP_DECX},
    {"ord",  OP_ORD},  {"ordi", OP_ORDI}, {"ordb", OP_ORDB}, {"ordc", OP_ORDC}, {"ordx", OP_ORDX},
    {"chr",  OP_CHR},
    {"ixa",  OP_IXA},  {"mov",  OP_MOV},  {"pck",  OP_PCK},  {"upk",  OP_UPK},
    {"sgs",  OP_SGS},  {"rgs",  OP_RGS},  {"uni",  OP_UNI},
    {"int",  OP_INT},  {"dif",  OP_DIF},  {"inn",  OP_INN},
    {"equa", OP_EQUA}, {"equi", OP_EQUI}, {"equr", OP_EQUR},
    {"equb", OP_EQUB}, {"equc", OP_EQUC}, {"equs", OP_EQUS}, {"equm", OP_EQUM},
    {"neqa", OP_NEQA}, {"neqi", OP_NEQI}, {"neqr", OP_NEQR},
    {"neqb", OP_NEQB}, {"neqc", OP_NEQC}, {"neqs", OP_NEQS}, {"neqm", OP_NEQM},
    {"geqi", OP_GEQI}, {"geqr", OP_GEQR}, {"geqb", OP_GEQB},
    {"geqc", OP_GEQC}, {"geqs", OP_GEQS}, {"geqm", OP_GEQM},
    {"grti", OP_GRTI}, {"grtr", OP_GRTR}, {"grtb", OP_GRTB},
    {"grtc", OP_GRTC}, {"grts", OP_GRTS}, {"grtm", OP_GRTM},
    {"leqi", OP_LEQI}, {"leqr", OP_LEQR}, {"leqb", OP_LEQB},
    {"leqc", OP_LEQC}, {"leqs", OP_LEQS}, {"leqm", OP_LEQM},
    {"lesi", OP_LESI}, {"lesr", OP_LESR}, {"lesb", OP_LESB},
    {"lesc", OP_LESC}, {"less", OP_LESS}, {"lesm", OP_LESM},
    {"ujp",  OP_UJP},  {"fjp",  OP_FJP},  {"tjp",  OP_TJP},
    {"xjp",  OP_XJP},  {"ujc",  OP_UJC},  {"ipj",  OP_IPJ},  {"stp",  OP_STP},
    {"mst",  OP_MST},  {"cup",  OP_CUP},  {"cip",  OP_CIP},
    {"lpa",  OP_LPA},  {"lip",  OP_LIP},  {"csp",  OP_CSP},
    {"dmp",  OP_DMP},  {"swp",  OP_SWP},
    {"dupi", OP_DUPI}, {"dupa", OP_DUPA}, {"dupr", OP_DUPR},
    {"dups", OP_DUPS}, {"dupb", OP_DUPB}, {"dupc", OP_DUPC},
    {"chki", OP_CHKI}, {"chka", OP_CHKA}, {"ckla", OP_CKLA},
    {"chks", OP_CHKS}, {"chkb", OP_CHKB}, {"chkc", OP_CHKC}, {"chkx", OP_CHKX},
    {"cks",  OP_CKS},  {"ckvi", OP_CKVI}, {"ckvx", OP_CKVX},
    {"ckvb", OP_CKVB}, {"ckvc", OP_CKVC}, {"cke",  OP_CKE},
    {"cta",  OP_CTA},  {"ctp",  OP_CTP},
    {"ivti", OP_IVTI}, {"ivtx", OP_IVTX}, {"ivtb", OP_IVTB}, {"ivtc", OP_IVTC},
    {"cvbi", OP_CVBI}, {"cvbx", OP_CVBX}, {"cvbb", OP_CVBB}, {"cvbc", OP_CVBC},
    {"inv",  OP_INV},  {"vbs",  OP_VBS},  {"vbe",  OP_VBE},
    {"wbs",  OP_WBS},  {"wbe",  OP_WBE},
    {NULL, OP_INVALID}
};

static P5Op lookup_op(const char *s) {
    for (size_t i = 0; k_op_names[i].name; i++) {
        if (strcmp(k_op_names[i].name, s) == 0) return k_op_names[i].op;
    }
    return OP_INVALID;
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static int64_t parse_i64(const char **pp) {
    const char *p = skip_ws(*pp);
    char *end = NULL;
    long long v = strtoll(p, &end, 10);
    if (end == p) {
        fprintf(stderr, "p5_to_pir: expected integer near '%s'\n", p);
        exit(1);
    }
    *pp = end;
    return (int64_t)v;
}

static int64_t parse_label_ref(const char **pp) {
    const char *p = skip_ws(*pp);
    if (*p != 'l') {
        fprintf(stderr, "p5_to_pir: expected 'l <num>' near '%s'\n", p);
        exit(1);
    }
    p++;
    int64_t lbl = parse_i64(&p);
    *pp = p;
    return lbl;
}

static void parse_p5_file(FILE *fp, P5Module *m) {
    char *line = NULL;
    size_t line_cap = 0;
    int q_count = 0;
    int32_t cur_src_line = 0;
    size_t file_line = 0;

    for (;;) {
        size_t len = 0;
        int ch = 0;
        while ((ch = fgetc(fp)) != EOF) {
            if (len + 2 >= line_cap) {
                line_cap = line_cap ? (line_cap * 2) : 256;
                line = (char *)xrealloc(line, line_cap);
            }
            if (ch == '\r') continue;
            if (ch == '\n') break;
            line[len++] = (char)ch;
        }
        if (ch == EOF && len == 0) break;
        if (!line) {
            line_cap = 256;
            line = (char *)xmalloc(line_cap);
        }
        line[len] = '\0';
        file_line++;
        if (len == 0) continue;

        char c0 = line[0];
        if (c0 == '!' || c0 == 'o') {
            continue;
        }
        if (c0 == ':') {
            const char *p = line + 1;
            cur_src_line = (int32_t)strtol(p, NULL, 10);
            continue;
        }
        if (c0 == 'g') {
            const char *p = line + 1;
            m->gbsiz = parse_i64(&p);
            continue;
        }
        if (c0 == 'f') {
            const char *p = line + 1;
            m->faults += parse_i64(&p);
            continue;
        }
        if (c0 == 'q') {
            q_count++;
            if (q_count >= 2) break;
            continue;
        }
        if (c0 == 'v') {
            const char *p = skip_ws(line + 1);
            int64_t lbl = parse_label_ref(&p);
            int64_t cnt = parse_i64(&p);
            if (m->n_vtabs >= m->cap_vtabs) {
                m->cap_vtabs = m->cap_vtabs ? (m->cap_vtabs * 2) : 16;
                m->vtabs = (VTab *)xrealloc(m->vtabs, m->cap_vtabs * sizeof(VTab));
            }
            VTab *vt = &m->vtabs[m->n_vtabs++];
            vt->label = lbl;
            size_t cap = (size_t)(cnt > 0 ? cnt : 4) + 4;
            vt->vals = (int64_t *)xmalloc(cap * sizeof(int64_t));
            vt->count = 0;
            vt->vals[vt->count++] = cnt;
            for (;;) {
                p = skip_ws(p);
                if (!*p) break;
                if (vt->count >= cap) {
                    cap *= 2;
                    vt->vals = (int64_t *)xrealloc(vt->vals, cap * sizeof(int64_t));
                }
                vt->vals[vt->count++] = parse_i64(&p);
            }
            continue;
        }
        if (c0 == 'l' && (line[1] == ' ' || isdigit((unsigned char)line[1]))) {
            const char *p = line + 1;
            int64_t lbl = parse_i64(&p);
            label_ensure(&m->labels, lbl);
            p = skip_ws(p);
            if (*p == '=') {
                p++;
                int64_t val = parse_i64(&p);
                m->labels.const_vals[lbl] = val;
                m->labels.const_set[lbl] = true;
            } else {
                if (q_count == 0) {
                    Inst *in = push_inst(&m->insts, &m->n_insts, &m->cap_insts);
                    in->op = OP_LABEL;
                    in->lbl = lbl;
                    in->src_line = cur_src_line;
                    m->labels.code_inst[lbl] = (int32_t)(m->n_insts - 1);
                }
            }
            continue;
        }

        /* Instruction line (starts with space in P5) */
        const char *p = skip_ws(line);
        if (!*p) continue;
        char opbuf[16];
        size_t oi = 0;
        while (isalpha((unsigned char)*p) && oi + 1 < sizeof(opbuf)) {
            opbuf[oi++] = *p++;
        }
        opbuf[oi] = '\0';
        P5Op op = lookup_op(opbuf);
        if (op == OP_INVALID) {
            fprintf(stderr, "p5_to_pir: line %zu: unknown opcode '%s' in '%s'\n",
                    file_line, opbuf, line);
            exit(1);
        }

        Inst *in = (q_count == 0)
            ? push_inst(&m->insts, &m->n_insts, &m->cap_insts)
            : push_inst(&m->main_insts, &m->n_main_insts, &m->cap_main_insts);
        in->op = op;
        in->src_line = cur_src_line;

        switch (op) {
        case OP_LODI: case OP_LODA: case OP_LODR: case OP_LODS:
        case OP_LODB: case OP_LODC: case OP_LODX:
        case OP_STRI: case OP_STRA: case OP_STRR: case OP_STRS:
        case OP_STRB: case OP_STRC: case OP_STRX:
        case OP_LDA:  case OP_LIP:
            in->p = parse_i64(&p);
            in->q = parse_i64(&p);
            break;

        case OP_LDOI: case OP_LDOA: case OP_LDOR: case OP_LDOS:
        case OP_LDOB: case OP_LDOC: case OP_LDOX:
        case OP_SROI: case OP_SROA: case OP_SROR: case OP_SROS:
        case OP_SROB: case OP_SROC: case OP_SROX:
        case OP_LAO:
        case OP_INDI: case OP_INDA: case OP_INDR: case OP_INDS:
        case OP_INDB: case OP_INDC: case OP_INDX:
        case OP_INCI: case OP_INCA: case OP_INCB: case OP_INCC: case OP_INCX:
        case OP_DECI: case OP_DECB: case OP_DECC: case OP_DECX:
        case OP_IXA:  case OP_MOV:  case OP_DMP:  case OP_SWP:
        case OP_EQUA: case OP_EQUI: case OP_EQUR: case OP_EQUB: case OP_EQUC: case OP_EQUS:
        case OP_NEQA: case OP_NEQI: case OP_NEQR: case OP_NEQB: case OP_NEQC: case OP_NEQS:
        case OP_GEQI: case OP_GEQR: case OP_GEQB: case OP_GEQC: case OP_GEQS:
        case OP_GRTI: case OP_GRTR: case OP_GRTB: case OP_GRTC: case OP_GRTS:
        case OP_LEQI: case OP_LEQR: case OP_LEQB: case OP_LEQC: case OP_LEQS:
        case OP_LESI: case OP_LESR: case OP_LESB: case OP_LESC: case OP_LESS:
            if (op == OP_EQUA || op == OP_EQUI || op == OP_EQUR || op == OP_EQUB ||
                op == OP_EQUC || op == OP_EQUS || op == OP_NEQA || op == OP_NEQI ||
                op == OP_NEQR || op == OP_NEQB || op == OP_NEQC || op == OP_NEQS ||
                op == OP_GEQI || op == OP_GEQR || op == OP_GEQB || op == OP_GEQC ||
                op == OP_GEQS || op == OP_GRTI || op == OP_GRTR || op == OP_GRTB ||
                op == OP_GRTC || op == OP_GRTS || op == OP_LEQI || op == OP_LEQR ||
                op == OP_LEQB || op == OP_LEQC || op == OP_LEQS || op == OP_LESI ||
                op == OP_LESR || op == OP_LESB || op == OP_LESC || op == OP_LESS) {
                /* no operand */
            } else {
                in->q = parse_i64(&p);
            }
            break;

        case OP_EQUM: case OP_NEQM: case OP_GEQM: case OP_GRTM: case OP_LEQM: case OP_LESM:
        case OP_CKVI: case OP_CKVX: case OP_CKVB: case OP_CKVC:
        case OP_VBS:  case OP_CIP:  case OP_LDCI: case OP_LDCB:
            in->q = parse_i64(&p);
            break;

        case OP_LDCR: {
            p = skip_ws(p);
            in->rval = strtod(p, NULL);
            break;
        }

        case OP_LDCC: {
            p = skip_ws(p);
            if (*p == '\'') {
                p++;
                in->q = (int64_t)(unsigned char)*p;
            } else {
                in->q = parse_i64(&p);
            }
            break;
        }

        case OP_LDCS: {
            p = skip_ws(p);
            if (*p != '(') {
                fprintf(stderr, "p5_to_pir: line %zu: expected '(' in ldcs\n", file_line);
                exit(1);
            }
            p++;
            memset(in->set_words, 0, sizeof(in->set_words));
            for (;;) {
                p = skip_ws(p);
                if (*p == ')' || !*p) break;
                int64_t v = parse_i64(&p);
                if (v >= 0 && v <= 255) {
                    in->set_words[(uint64_t)v >> 6] |= 1ULL << ((uint64_t)v & 63U);
                }
            }
            in->str_id = add_set_const(m, in->set_words);
            break;
        }

        case OP_LCA: {
            int64_t slen = parse_i64(&p);
            p = skip_ws(p);
            if (*p != '\'') {
                fprintf(stderr, "p5_to_pir: line %zu: expected quote in lca\n", file_line);
                exit(1);
            }
            p++;
            uint8_t *buf = (uint8_t *)xmalloc((size_t)(slen > 0 ? slen : 1));
            memset(buf, ' ', (size_t)(slen > 0 ? slen : 0));
            int64_t pos = 0;
            while (*p) {
                if (*p == '\'') {
                    if (p[1] == '\'') {
                        if (pos < slen) buf[pos++] = '\'';
                        p += 2;
                    } else {
                        break;
                    }
                } else {
                    if (pos < slen) buf[pos++] = (uint8_t)*p;
                    p++;
                }
            }
            in->q = slen;
            in->str_id = add_string_const(m, buf, slen);
            free(buf);
            break;
        }

        case OP_PCK: case OP_UPK:
        case OP_CHKI: case OP_CHKA: case OP_CKLA: case OP_CHKS:
        case OP_CHKB: case OP_CHKC: case OP_CHKX:
            in->q = parse_i64(&p);
            in->q1 = parse_i64(&p);
            break;

        case OP_CTA:
        case OP_IVTI: case OP_IVTX: case OP_IVTB: case OP_IVTC:
        case OP_CVBI: case OP_CVBX: case OP_CVBB: case OP_CVBC:
            in->q = parse_i64(&p);
            in->q1 = parse_i64(&p);
            in->lbl = parse_label_ref(&p);
            break;

        case OP_MST: case OP_CUP: case OP_IPJ: case OP_LPA:
            in->p = parse_i64(&p);
            in->lbl = parse_label_ref(&p);
            break;

        case OP_ENTS: case OP_ENTE:
        case OP_UJP:  case OP_FJP: case OP_TJP: case OP_XJP:
            in->lbl = parse_label_ref(&p);
            break;

        case OP_CSP: {
            p = skip_ws(p);
            size_t ci = 0;
            while (isalpha((unsigned char)*p) && ci + 1 < sizeof(in->csp_name)) {
                in->csp_name[ci++] = *p++;
            }
            in->csp_name[ci] = '\0';
            break;
        }

        case OP_LABEL:
        case OP_RETP: case OP_RETI: case OP_RETR: case OP_RETB: case OP_RETC: case OP_RETA: case OP_RETX:
        case OP_STOI: case OP_STOA: case OP_STOR: case OP_STOS: case OP_STOB: case OP_STOC: case OP_STOX:
        case OP_LDCN:
        case OP_ADI: case OP_ADR: case OP_SBI: case OP_SBR: case OP_MPI: case OP_MPR:
        case OP_DVI: case OP_DVR: case OP_MOD: case OP_NGI: case OP_NGR: case OP_ABI: case OP_ABR:
        case OP_SQI: case OP_SQR: case OP_FLT: case OP_FLO: case OP_TRC: case OP_RND:
        case OP_ODD: case OP_AND: case OP_IOR: case OP_NOT:
        case OP_ORD: case OP_ORDI: case OP_ORDB: case OP_ORDC: case OP_ORDX: case OP_CHR:
        case OP_SGS: case OP_RGS: case OP_UNI: case OP_INT: case OP_DIF: case OP_INN:
        case OP_UJC: case OP_STP:
        case OP_DUPI: case OP_DUPA: case OP_DUPR: case OP_DUPS: case OP_DUPB: case OP_DUPC:
        case OP_CKS: case OP_CKE: case OP_CTP: case OP_INV: case OP_VBE: case OP_WBS: case OP_WBE:
            break;

        case OP_INVALID:
            break;
        }
    }
    free(line);
}

/* ========================================================================= */
/* Pass 1: Procedure & Control-Flow Analysis                                 */
/* ========================================================================= */

static ProcInfo *find_proc_by_entry(P5Module *m, int64_t entry_lbl) {
    for (size_t i = 0; i < m->n_procs; i++) {
        if (m->procs[i].entry_label == entry_lbl) return &m->procs[i];
    }
    return NULL;
}

static void add_proc_ipj_label(ProcInfo *pr, int64_t lbl) {
    for (size_t i = 0; i < pr->n_ipj_labels; i++) {
        if (pr->ipj_labels[i] == lbl) return;
    }
    pr->ipj_labels = (int64_t *)xrealloc(pr->ipj_labels, (pr->n_ipj_labels + 1) * sizeof(int64_t));
    pr->ipj_labels[pr->n_ipj_labels++] = lbl;
    pr->has_ipj_target = true;
}

static void analyze_module(P5Module *m) {
    if (m->faults > 0) {
        fprintf(stderr, "p5_to_pir: source program had %" PRId64 " compile errors\n", m->faults);
        exit(1);
    }

    /* 1. Discover procedures by finding `ents` instructions */
    for (size_t i = 0; i < m->n_insts; i++) {
        if (m->insts[i].op == OP_ENTS) {
            if (i == 0 || m->insts[i - 1].op != OP_LABEL) {
                die("ents not preceded by entry label");
            }
            if (m->n_procs >= m->cap_procs) {
                m->cap_procs = m->cap_procs ? (m->cap_procs * 2) : 64;
                m->procs = (ProcInfo *)xrealloc(m->procs, m->cap_procs * sizeof(ProcInfo));
            }
            ProcInfo *pr = &m->procs[m->n_procs++];
            memset(pr, 0, sizeof(*pr));
            pr->entry_label = m->insts[i - 1].lbl;
            int64_t flbl = m->insts[i].lbl;
            label_ensure(&m->labels, flbl);
            if (!m->labels.const_set[flbl]) {
                die("missing frame size constant for ents");
            }
            int64_t fn = -m->labels.const_vals[flbl];
            if (fn < 56) fn = 56;
            fn = (fn + 7) & ~7LL;
            pr->frame_neg = fn;
            pr->start_idx = i - 1;
            if (m->n_procs >= 2) {
                m->procs[m->n_procs - 2].end_idx = i - 1;
            }
        }
    }
    if (m->n_procs > 0) {
        m->procs[m->n_procs - 1].end_idx = m->n_insts;
    }

    /* 2. Record label -> owning proc, return kinds, call/set usage, escape info, xjp tables */
    for (size_t pi = 0; pi < m->n_procs; pi++) {
        ProcInfo *pr = &m->procs[pi];
        pr->ret_kind = RET_VOID;
        pr->min_lda0_off = INT64_MAX;
        for (size_t i = pr->start_idx; i < pr->end_idx; i++) {
            Inst *in = &m->insts[i];
            if (in->op == OP_LABEL) {
                label_ensure(&m->labels, in->lbl);
                m->labels.label_proc[in->lbl] = (int32_t)pi;
            } else if (in->op == OP_RETP) {
                pr->ret_kind = RET_VOID;
            } else if (in->op == OP_RETI || in->op == OP_RETB || in->op == OP_RETC || in->op == OP_RETX) {
                pr->ret_kind = RET_I64;
            } else if (in->op == OP_RETR) {
                pr->ret_kind = RET_F64;
            } else if (in->op == OP_RETA) {
                pr->ret_kind = RET_PTR;
            } else if (in->op == OP_MST) {
                if (in->p == 0) pr->has_child_sl = true;
            } else if (in->op == OP_LPA) {
                if (in->p == 0) pr->has_child_sl = true;
                ProcInfo *callee = find_proc_by_entry(m, in->lbl);
                if (callee) callee->addr_taken = true;
            } else if (in->op == OP_LDA) {
                if (in->p == 0 && in->q < pr->min_lda0_off) {
                    pr->min_lda0_off = in->q;
                }
            } else if (in->op == OP_CUP) {
                pr->uses_calls = true;
                if (in->p > pr->max_call_args) pr->max_call_args = in->p;
                ProcInfo *callee = find_proc_by_entry(m, in->lbl);
                if (callee && in->p > callee->max_in_args) callee->max_in_args = in->p;
            } else if (in->op == OP_CIP) {
                pr->uses_calls = true;
                if (in->q > pr->max_call_args) pr->max_call_args = in->q;
            } else if (in->op == OP_LDCS || in->op == OP_LODS || in->op == OP_LDOS || in->op == OP_INDS ||
                       in->op == OP_STRS || in->op == OP_SROS || in->op == OP_STOS ||
                       in->op == OP_SGS  || in->op == OP_RGS  || in->op == OP_UNI  || in->op == OP_INT || in->op == OP_DIF ||
                       in->op == OP_INN  || in->op == OP_EQUS || in->op == OP_NEQS || in->op == OP_GEQS || in->op == OP_LEQS ||
                       in->op == OP_CHKS || in->op == OP_DUPS) {
                pr->uses_sets = true;
            } else if (in->op == OP_CSP) {
                if (strcmp(in->csp_name, "nwl") == 0 || strcmp(in->csp_name, "dsl") == 0) {
                    pr->uses_tags = true;
                }
            } else if (in->op == OP_XJP) {
                label_ensure(&m->labels, in->lbl);
                int32_t tidx = m->labels.code_inst[in->lbl];
                if (tidx >= 0) {
                    size_t k = (size_t)tidx + 1;
                    while (k < pr->end_idx &&
                           (m->insts[k].op == OP_UJP || m->insts[k].op == OP_UJC)) {
                        m->insts[k].in_xjp_table = true;
                        k++;
                    }
                }
            }
        }
    }

    /* 3. Find all ipj targets and mark their owning procedures */
    for (size_t i = 0; i < m->n_insts; i++) {
        if (m->insts[i].op == OP_IPJ) {
            m->has_any_ipj = true;
            int64_t tlbl = m->insts[i].lbl;
            label_ensure(&m->labels, tlbl);
            int32_t owner = m->labels.label_proc[tlbl];
            if (owner >= 0 && (size_t)owner < m->n_procs) {
                add_proc_ipj_label(&m->procs[owner], tlbl);
            }
        }
    }

    /* 4. Find main entry label from startup preamble */
    m->main_entry_label = -1;
    for (size_t i = 0; i < m->n_main_insts; i++) {
        if (m->main_insts[i].op == OP_CUP) {
            m->main_entry_label = m->main_insts[i].lbl;
            break;
        }
    }
    if (m->main_entry_label < 0 && m->n_procs > 0) {
        m->main_entry_label = m->procs[m->n_procs - 1].entry_label;
    }
}

/* ========================================================================= */
/* Pass 2: PIR v1.0.0 HIR Code Generator                                     */
/* ========================================================================= */

typedef enum {
    VK_I64 = 0,
    VK_F64,
    VK_PTR,
    VK_SET,    /* reg holds ptr to 32-byte set slot */
    VK_PROC,   /* reg holds ptr to 16-byte {fn_ptr, sl_ptr} closure slot */
    VK_RETBUF  /* reg holds ptr to 8-byte untyped indirect return buffer */
} ValKind;

typedef struct {
    ValKind kind;
    int32_t reg;       /* %v<reg> */
    bool is_const;
    int64_t const_val; /* valid when kind == VK_I64 && is_const */
} VSlot;

typedef struct {
    int32_t sl_reg;
    int64_t res_size;
} MstEntry;

#define MAX_VSTK 128
#define MAX_MST  32

typedef struct {
    int64_t off;
    int64_t size;
    char kind;       /* 'i'=i64, 'r'=f64, 'a'=ptr, 'b'=i8 (for b/c/x) */
    bool eligible;
    int32_t alloca_reg;
} PromoLocal;

#define MAX_PROMO 128

typedef struct {
    FILE *out;
    const P5Module *m;
    const ProcInfo *pr;
    bool checks;
    int32_t next_reg;
    int32_t next_blk;
    bool blk_term;

    VSlot stk[MAX_VSTK];
    int sp;
    MstEntry mst[MAX_MST];
    int mst_sp;

    int32_t mp_reg;
    int32_t call_args_reg;
    int32_t call_ret_reg;
    int32_t ret_pool_idx;
    int32_t tag_buf_reg;
    int32_t set_pool_reg;
    int32_t set_pool_idx;
    int32_t proc_pool_reg;
    int32_t proc_pool_idx;

    int32_t spill_i64[16];
    int32_t spill_f64[16];
    int32_t spill_ptr[16];
    bool has_spills;

    PromoLocal promos[MAX_PROMO];
    int n_promos;
} Emitter;

static char canonical_scalar_kind(char k, int64_t *out_sz) {
    if (k == 'i') { *out_sz = 8; return 'i'; }
    if (k == 'r') { *out_sz = 8; return 'r'; }
    if (k == 'a') { *out_sz = 8; return 'a'; }
    if (k == 'b' || k == 'c' || k == 'x') { *out_sz = 1; return 'b'; }
    *out_sz = 32;
    return 's';
}

static int find_promo(const Emitter *e, int64_t off, char kind) {
    int64_t sz = 0;
    char ck = canonical_scalar_kind(kind, &sz);
    for (int i = 0; i < e->n_promos; i++) {
        if (e->promos[i].eligible && e->promos[i].off == off && e->promos[i].kind == ck) {
            return i;
        }
    }
    return -1;
}

static void collect_promo_locals(Emitter *e, const P5Module *m, const ProcInfo *pr) {
    e->n_promos = 0;
    if (pr->has_child_sl || pr->has_ipj_target) return;

    /* Record every direct local access (p == 0, q < 0) */
    for (size_t i = pr->start_idx + 1; i < pr->end_idx; i++) {
        const Inst *in = &m->insts[i];
        if (in->in_xjp_table) continue;
        char raw_k = 0;
        if (in->op == OP_LODI || in->op == OP_STRI) raw_k = 'i';
        else if (in->op == OP_LODR || in->op == OP_STRR) raw_k = 'r';
        else if (in->op == OP_LODA || in->op == OP_STRA) raw_k = 'a';
        else if (in->op == OP_LODB || in->op == OP_STRB ||
                 in->op == OP_LODC || in->op == OP_STRC ||
                 in->op == OP_LODX || in->op == OP_STRX) raw_k = 'b';
        else if (in->op == OP_LODS || in->op == OP_STRS) raw_k = 's';
        else if (in->op == OP_LIP) raw_k = 'p';
        if (!raw_k || in->p != 0 || in->q >= 0) continue;
        int64_t sz = (raw_k == 'p') ? 16 : 0;
        char ck = (raw_k == 'p') ? 'p' : canonical_scalar_kind(raw_k, &sz);
        int found = -1;
        for (int k = 0; k < e->n_promos; k++) {
            if (e->promos[k].off == in->q) { found = k; break; }
        }
        if (found >= 0) {
            if (e->promos[found].kind != ck || e->promos[found].size != sz) {
                e->promos[found].eligible = false;
                if (sz > e->promos[found].size) e->promos[found].size = sz;
            }
        } else if (e->n_promos < MAX_PROMO) {
            PromoLocal *pl = &e->promos[e->n_promos++];
            pl->off = in->q;
            pl->size = sz;
            pl->kind = ck;
            pl->eligible = (ck == 'i' || ck == 'r' || ck == 'a' || ck == 'b') &&
                           (in->q + sz <= pr->min_lda0_off);
            pl->alloca_reg = -1;
        }
    }

    /* Disqualify any pair of local slots whose byte ranges overlap */
    for (int i = 0; i < e->n_promos; i++) {
        if (!e->promos[i].eligible) continue;
        int64_t a0 = e->promos[i].off, a1 = a0 + e->promos[i].size;
        for (int j = 0; j < e->n_promos; j++) {
            if (i == j) continue;
            int64_t b0 = e->promos[j].off, b1 = b0 + e->promos[j].size;
            if (a0 < b1 && b0 < a1) {
                e->promos[i].eligible = false;
                break;
            }
        }
    }
}

static int32_t fresh_reg(Emitter *e) {
    return e->next_reg++;
}

static int32_t fresh_blk(Emitter *e) {
    return e->next_blk++;
}

static void emit_spill_stack(Emitter *e) {
    for (int k = 0; k < e->sp && k < 16; k++) {
        VSlot s = e->stk[k];
        if (s.kind == VK_I64) {
            fprintf(e->out, "    store.i64 %%v%d, %%v%d, align 8\n", s.reg, e->spill_i64[k]);
        } else if (s.kind == VK_F64) {
            fprintf(e->out, "    store.f64 %%v%d, %%v%d, align 8\n", s.reg, e->spill_f64[k]);
        } else if (s.kind == VK_PTR || s.kind == VK_SET || s.kind == VK_PROC || s.kind == VK_RETBUF) {
            fprintf(e->out, "    store.ptr %%v%d, %%v%d, align 8\n", s.reg, e->spill_ptr[k]);
        }
    }
}

typedef struct {
    bool visited;
    int sp;
    ValKind kinds[16];
} LblStack;

static int lbl_local_index(const int64_t *lbls, size_t n, int64_t target) {
    for (size_t i = 0; i < n; i++) {
        if (lbls[i] == target) return (int)i;
    }
    return -1;
}

static int64_t slot_byte_size(ValKind k) {
    switch (k) {
    case VK_I64: case VK_F64: case VK_PTR: case VK_RETBUF: return 8;
    case VK_SET: return 32;
    case VK_PROC: return 16;
    }
    return 8;
}

static void sim_step(const P5Module *m, const Inst *in, ValKind *stk, int *sp,
                     int64_t *mst_res, int *mst_sp) {
    int top = *sp;
    #define SPUSH(K) do { if (top < 16) stk[top] = (K); top++; } while (0)
    #define SPOP(N)  do { top -= (N); if (top < 0) top = 0; } while (0)
    switch (in->op) {
    case OP_LABEL: case OP_ENTS: case OP_ENTE:
    case OP_ORD: case OP_ORDI: case OP_ORDB: case OP_ORDC: case OP_ORDX: case OP_CHR:
    case OP_VBE: case OP_WBS: case OP_WBE:
    case OP_CHKI: case OP_CHKA: case OP_CKLA: case OP_CHKS: case OP_CHKB: case OP_CHKC: case OP_CHKX:
    case OP_CTA: case OP_CTP:
    case OP_IVTI: case OP_IVTX: case OP_IVTB: case OP_IVTC:
    case OP_CVBI: case OP_CVBX: case OP_CVBB: case OP_CVBC:
    case OP_NGI: case OP_NGR: case OP_ABI: case OP_ABR: case OP_SQI: case OP_SQR:
    case OP_ODD: case OP_NOT:
    case OP_INCI: case OP_INCA: case OP_INCB: case OP_INCC: case OP_INCX:
    case OP_DECI: case OP_DECB: case OP_DECC: case OP_DECX:
    case OP_UJP: case OP_UJC: case OP_IPJ: case OP_STP:
    case OP_RETP: case OP_RETI: case OP_RETR: case OP_RETB: case OP_RETC: case OP_RETA: case OP_RETX:
    case OP_INVALID:
        break;
    case OP_LODI: case OP_LODB: case OP_LODC: case OP_LODX:
    case OP_LDOI: case OP_LDOB: case OP_LDOC: case OP_LDOX:
    case OP_LDCI: case OP_LDCB: case OP_LDCC: case OP_CKS:
        SPUSH(VK_I64); break;
    case OP_LODA: case OP_LDOA: case OP_LDA: case OP_LAO: case OP_LCA: case OP_LDCN:
        SPUSH(VK_PTR); break;
    case OP_LODR: case OP_LDOR: case OP_LDCR:
        SPUSH(VK_F64); break;
    case OP_LODS: case OP_LDOS: case OP_LDCS:
        SPUSH(VK_SET); break;
    case OP_LPA: case OP_LIP:
        SPUSH(VK_PROC); break;
    case OP_INDI: case OP_INDB: case OP_INDC: case OP_INDX:
        SPOP(1); SPUSH(VK_I64); break;
    case OP_INDA:
        SPOP(1); SPUSH(VK_PTR); break;
    case OP_INDR:
        SPOP(1); SPUSH(VK_F64); break;
    case OP_INDS:
        SPOP(1); SPUSH(VK_SET); break;
    case OP_STRI: case OP_STRA: case OP_STRR: case OP_STRS: case OP_STRB: case OP_STRC: case OP_STRX:
    case OP_SROI: case OP_SROA: case OP_SROR: case OP_SROS: case OP_SROB: case OP_SROC: case OP_SROX:
    case OP_VBS: case OP_INV: case OP_DMP: case OP_FJP: case OP_TJP: case OP_XJP:
        SPOP(1); break;
    case OP_STOI: case OP_STOA: case OP_STOR: case OP_STOS: case OP_STOB: case OP_STOC: case OP_STOX:
    case OP_MOV: case OP_CKE:
        SPOP(2); break;
    case OP_PCK: case OP_UPK:
        SPOP(3); break;
    case OP_ADI: case OP_SBI: case OP_MPI: case OP_DVI: case OP_MOD:
    case OP_AND: case OP_IOR: case OP_INN:
    case OP_EQUA: case OP_EQUI: case OP_EQUR: case OP_EQUB: case OP_EQUC: case OP_EQUS: case OP_EQUM:
    case OP_NEQA: case OP_NEQI: case OP_NEQR: case OP_NEQB: case OP_NEQC: case OP_NEQS: case OP_NEQM:
    case OP_GEQI: case OP_GEQR: case OP_GEQB: case OP_GEQC: case OP_GEQS: case OP_GEQM:
    case OP_GRTI: case OP_GRTR: case OP_GRTB: case OP_GRTC: case OP_GRTS: case OP_GRTM:
    case OP_LEQI: case OP_LEQR: case OP_LEQB: case OP_LEQC: case OP_LEQS: case OP_LEQM:
    case OP_LESI: case OP_LESR: case OP_LESB: case OP_LESC: case OP_LESS: case OP_LESM:
        SPOP(2); SPUSH(VK_I64); break;
    case OP_ADR: case OP_SBR: case OP_MPR: case OP_DVR:
        SPOP(2); SPUSH(VK_F64); break;
    case OP_IXA:
        SPOP(2); SPUSH(VK_PTR); break;
    case OP_FLT:
        SPOP(1); SPUSH(VK_F64); break;
    case OP_FLO:
        SPOP(2); SPUSH(VK_F64); SPUSH(VK_F64); break;
    case OP_TRC: case OP_RND:
        SPOP(1); SPUSH(VK_I64); break;
    case OP_SGS:
        SPOP(1); SPUSH(VK_SET); break;
    case OP_RGS: case OP_UNI: case OP_INT: case OP_DIF:
        SPOP(2); SPUSH(VK_SET); break;
    case OP_CKVI: case OP_CKVX: case OP_CKVB: case OP_CKVC:
        /* (tag, acc) -> (tag, ok) */
        break;
    case OP_SWP:
        if (top >= 2 && top <= 16) {
            ValKind tmp = stk[top - 1];
            stk[top - 1] = stk[top - 2];
            stk[top - 2] = tmp;
        }
        break;
    case OP_DUPI: case OP_DUPA: case OP_DUPR: case OP_DUPS: case OP_DUPB: case OP_DUPC:
        if (top >= 1 && top < 16) {
            stk[top] = stk[top - 1];
        }
        top++;
        break;
    case OP_MST: {
        int64_t rsz = (in->lbl >= 0 && (size_t)in->lbl < m->labels.cap && m->labels.const_set[in->lbl])
                          ? m->labels.const_vals[in->lbl] : 0;
        if (*mst_sp < MAX_MST) mst_res[(*mst_sp)++] = rsz;
        break;
    }
    case OP_CUP: {
        int64_t rsz = (*mst_sp > 0) ? mst_res[--(*mst_sp)] : 0;
        int64_t rem = in->p;
        while (rem > 0 && top > 0) {
            ValKind k = (top - 1 < 16) ? stk[top - 1] : VK_I64;
            rem -= slot_byte_size(k);
            top--;
        }
        if (rsz > 0) {
            ProcInfo *callee = find_proc_by_entry((P5Module *)m, in->lbl);
            RetKind rk = callee ? callee->ret_kind : RET_I64;
            SPUSH(rk == RET_F64 ? VK_F64 : rk == RET_PTR ? VK_PTR : VK_I64);
        }
        break;
    }
    case OP_CIP: {
        int64_t rsz = (*mst_sp > 0) ? mst_res[--(*mst_sp)] : 0;
        SPOP(1); /* desc ptr */
        int64_t rem = in->q;
        while (rem > 0 && top > 0) {
            ValKind k = (top - 1 < 16) ? stk[top - 1] : VK_I64;
            rem -= slot_byte_size(k);
            top--;
        }
        if (rsz > 0) SPUSH(VK_RETBUF);
        break;
    }
    case OP_CSP: {
        const char *c = in->csp_name;
        if (strcmp(c, "wri") == 0 || strcmp(c, "wrc") == 0 || strcmp(c, "wrb") == 0 || strcmp(c, "wrr") == 0) {
            SPOP(2);
        } else if (strcmp(c, "wrs") == 0 || strcmp(c, "wrf") == 0 || strcmp(c, "rib") == 0 || strcmp(c, "rcb") == 0) {
            SPOP(3);
        } else if (strcmp(c, "wln") == 0 || strcmp(c, "rln") == 0 || strcmp(c, "fbv") == 0) {
            /* leaves file ptr */
        } else if (strcmp(c, "rdi") == 0 || strcmp(c, "rdr") == 0 || strcmp(c, "rdc") == 0 ||
                   strcmp(c, "fvb") == 0 || strcmp(c, "wbi") == 0 || strcmp(c, "wbx") == 0 ||
                   strcmp(c, "wbr") == 0 || strcmp(c, "wbc") == 0 || strcmp(c, "wbb") == 0) {
            SPOP(1);
        } else if (strcmp(c, "wbf") == 0 || strcmp(c, "rbf") == 0) {
            SPOP(2);
        } else if (strcmp(c, "rbr") == 0) {
            SPOP(4);
        } else if (strcmp(c, "get") == 0 || strcmp(c, "put") == 0 || strcmp(c, "rsf") == 0 ||
                   strcmp(c, "rwf") == 0 || strcmp(c, "pag") == 0 || strcmp(c, "rsb") == 0 || strcmp(c, "rwb") == 0) {
            SPOP(1);
        } else if (strcmp(c, "eof") == 0 || strcmp(c, "eln") == 0 || strcmp(c, "efb") == 0) {
            SPOP(1); SPUSH(VK_I64);
        } else if (strcmp(c, "gbf") == 0 || strcmp(c, "pbf") == 0 || strcmp(c, "new") == 0 || strcmp(c, "dsp") == 0) {
            SPOP(2);
        } else if (strcmp(c, "nwl") == 0 || strcmp(c, "dsl") == 0) {
            /* stack height resets after nwl/dsl (statement level) */
            top = 0;
        } else if (strcmp(c, "sin") == 0 || strcmp(c, "cos") == 0 || strcmp(c, "exp") == 0 ||
                   strcmp(c, "log") == 0 || strcmp(c, "sqt") == 0 || strcmp(c, "atn") == 0) {
            SPOP(1); SPUSH(VK_F64);
        }
        break;
    }
    }
    #undef SPUSH
    #undef SPOP
    *sp = top;
}

static void push_slot(Emitter *e, ValKind k, int32_t reg) {
    if (e->sp >= MAX_VSTK) die("virtual stack overflow");
    e->stk[e->sp].kind = k;
    e->stk[e->sp].reg = reg;
    e->stk[e->sp].is_const = false;
    e->stk[e->sp].const_val = 0;
    e->sp++;
}

static void push_i64_const(Emitter *e, int64_t val) {
    int32_t r = fresh_reg(e);
    fprintf(e->out, "    %%v%d = const.i64 %" PRId64 "\n", r, val);
    push_slot(e, VK_I64, r);
    e->stk[e->sp - 1].is_const = true;
    e->stk[e->sp - 1].const_val = val;
}

static VSlot pop_raw(Emitter *e) {
    if (e->sp <= 0) die("virtual stack underflow");
    return e->stk[--e->sp];
}

static int32_t slot_as_i64(Emitter *e, VSlot s) {
    if (s.kind == VK_I64) return s.reg;
    if (s.kind == VK_RETBUF) {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.i64 %%v%d, align 8\n", r, s.reg);
        return r;
    }
    if (s.kind == VK_PTR) {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = ptrtoint.i64 %%v%d\n", r, s.reg);
        return r;
    }
    fprintf(stderr, "p5_to_pir: proc L%" PRId64 ": expected i64 on stack (got kind %d)\n",
            e->pr->entry_label, (int)s.kind);
    exit(1);
}

static int32_t slot_as_f64(Emitter *e, VSlot s) {
    if (s.kind == VK_F64) return s.reg;
    if (s.kind == VK_RETBUF) {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.f64 %%v%d, align 8\n", r, s.reg);
        return r;
    }
    die("expected f64 on stack");
    return 0;
}

static int32_t slot_as_ptr(Emitter *e, VSlot s) {
    if (s.kind == VK_PTR) return s.reg;
    if (s.kind == VK_RETBUF) {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.ptr %%v%d, align 8\n", r, s.reg);
        return r;
    }
    if (s.kind == VK_I64) {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = inttoptr.ptr %%v%d\n", r, s.reg);
        return r;
    }
    die("expected ptr on stack");
    return 0;
}

static int32_t slot_as_set(Emitter *e, VSlot s) {
    (void)e;
    if (s.kind != VK_SET) die("expected set on stack");
    return s.reg;
}

static int32_t pop_i64(Emitter *e) { return slot_as_i64(e, pop_raw(e)); }
static int32_t pop_f64(Emitter *e) { return slot_as_f64(e, pop_raw(e)); }
static int32_t pop_ptr(Emitter *e) { return slot_as_ptr(e, pop_raw(e)); }
static int32_t pop_set(Emitter *e) { return slot_as_set(e, pop_raw(e)); }

static int32_t alloc_set_slot(Emitter *e) {
    int32_t idx = e->set_pool_idx++ & 31;
    int32_t r = fresh_reg(e);
    fprintf(e->out, "    %%v%d = ptr_add.i64 %%v%d, %d\n", r, e->set_pool_reg, idx * 32);
    return r;
}

static int32_t alloc_proc_slot(Emitter *e) {
    int32_t idx = e->proc_pool_idx++ & 15;
    int32_t r = fresh_reg(e);
    fprintf(e->out, "    %%v%d = ptr_add.i64 %%v%d, %d\n", r, e->proc_pool_reg, idx * 16);
    return r;
}

static int32_t emit_base_ptr(Emitter *e, int64_t p) {
    int32_t cur = e->mp_reg;
    for (int64_t i = 0; i < p; i++) {
        int32_t sl_addr = fresh_reg(e);
        int32_t next = fresh_reg(e);
        fprintf(e->out, "    %%v%d = ptr_add.i64 %%v%d, -8\n", sl_addr, cur);
        fprintf(e->out, "    %%v%d = load.ptr %%v%d, align 8\n", next, sl_addr);
        cur = next;
    }
    return cur;
}

static int32_t emit_addr_offset(Emitter *e, int32_t base, int64_t off) {
    if (off == 0) return base;
    int32_t r = fresh_reg(e);
    fprintf(e->out, "    %%v%d = ptr_add.i64 %%v%d, %" PRId64 "\n", r, base, off);
    return r;
}

static void emit_trap_if(Emitter *e, int32_t cond_i8, int64_t code) {
    int32_t b_bad = fresh_blk(e);
    int32_t b_ok  = fresh_blk(e);
    fprintf(e->out, "    br %%v%d, T%d, T%d\n", cond_i8, b_bad, b_ok);
    fprintf(e->out, "T%d:\n", b_bad);
    fprintf(e->out, "    call @__p5_trap_code(%" PRId64 ")\n", code);
    fprintf(e->out, "    trap\n");
    fprintf(e->out, "T%d:\n", b_ok);
}

static void emit_load_typed(Emitter *e, int32_t addr, char kind) {
    switch (kind) {
    case 'i': {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.i64 %%v%d, align 1\n", r, addr);
        push_slot(e, VK_I64, r);
        break;
    }
    case 'a': {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.ptr %%v%d, align 1\n", r, addr);
        push_slot(e, VK_PTR, r);
        break;
    }
    case 'r': {
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.f64 %%v%d, align 1\n", r, addr);
        push_slot(e, VK_F64, r);
        break;
    }
    case 'b': case 'c': case 'x': {
        int32_t b = fresh_reg(e);
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = load.i8 %%v%d, align 1\n", b, addr);
        fprintf(e->out, "    %%v%d = zext.i64 %%v%d\n", r, b);
        push_slot(e, VK_I64, r);
        break;
    }
    case 's': {
        int32_t slot = alloc_set_slot(e);
        fprintf(e->out, "    memcpy %%v%d, %%v%d, 32, align 1\n", slot, addr);
        push_slot(e, VK_SET, slot);
        break;
    }
    default:
        die("unknown load kind");
    }
}

static void emit_store_typed(Emitter *e, int32_t addr, char kind) {
    switch (kind) {
    case 'i': {
        int32_t v = pop_i64(e);
        fprintf(e->out, "    store.i64 %%v%d, %%v%d, align 1\n", v, addr);
        break;
    }
    case 'a': {
        int32_t v = pop_ptr(e);
        fprintf(e->out, "    store.ptr %%v%d, %%v%d, align 1\n", v, addr);
        break;
    }
    case 'r': {
        int32_t v = pop_f64(e);
        fprintf(e->out, "    store.f64 %%v%d, %%v%d, align 1\n", v, addr);
        break;
    }
    case 'b': case 'c': case 'x': {
        int32_t v = pop_i64(e);
        int32_t b = fresh_reg(e);
        fprintf(e->out, "    %%v%d = trunc.i8 %%v%d\n", b, v);
        fprintf(e->out, "    store.i8 %%v%d, %%v%d, align 1\n", b, addr);
        break;
    }
    case 's': {
        int32_t src = pop_set(e);
        fprintf(e->out, "    memcpy %%v%d, %%v%d, 32, align 1\n", addr, src);
        break;
    }
    default:
        die("unknown store kind");
    }
}

static void emit_pack_call_args(Emitter *e, int64_t p_bytes) {
    if (p_bytes <= 0) return;
    /*
     * On P5's downward-growing stack, arguments were pushed left-to-right:
     * arg_0 occupies [p_bytes - s0 .. p_bytes - 1],
     * arg_1 occupies [p_bytes - s0 - s1 .. p_bytes - s0 - 1],
     * ...,
     * last arg occupies [0 .. s_last - 1].
     * Popping from top of virtual stack pops last arg first (offset 0), then ascending!
     */
    int64_t off = 0;
    while (off < p_bytes) {
        VSlot s = pop_raw(e);
        int64_t sz = slot_byte_size(s.kind);
        int32_t dst = emit_addr_offset(e, e->call_args_reg, off);
        switch (s.kind) {
        case VK_I64:
            fprintf(e->out, "    store.i64 %%v%d, %%v%d, align 1\n", s.reg, dst);
            break;
        case VK_F64:
            fprintf(e->out, "    store.f64 %%v%d, %%v%d, align 1\n", s.reg, dst);
            break;
        case VK_PTR:
            fprintf(e->out, "    store.ptr %%v%d, %%v%d, align 1\n", s.reg, dst);
            break;
        case VK_SET:
            fprintf(e->out, "    memcpy %%v%d, %%v%d, 32, align 1\n", dst, s.reg);
            break;
        case VK_PROC:
            fprintf(e->out, "    memcpy %%v%d, %%v%d, 16, align 1\n", dst, s.reg);
            break;
        case VK_RETBUF:
            fprintf(e->out, "    memcpy %%v%d, %%v%d, 8, align 1\n", dst, s.reg);
            break;
        }
        off += sz;
    }
    if (off != p_bytes) {
        fprintf(stderr, "p5_to_pir: call arg size mismatch (packed %" PRId64 " vs expected %" PRId64 ")\n",
                off, p_bytes);
        exit(1);
    }
}

static void emit_csp(Emitter *e, const char *name) {
    if (strcmp(name, "wri") == 0) {
        int32_t w = pop_i64(e);
        int32_t v = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wri(%%v%d, %%v%d, %%v%d)\n", f, v, w);
    } else if (strcmp(name, "wrc") == 0) {
        int32_t w = pop_i64(e);
        int32_t c = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wrc(%%v%d, %%v%d, %%v%d)\n", f, c, w);
    } else if (strcmp(name, "wrb") == 0) {
        int32_t w = pop_i64(e);
        int32_t b = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wrb(%%v%d, %%v%d, %%v%d)\n", f, b, w);
    } else if (strcmp(name, "wrs") == 0) {
        int32_t l = pop_i64(e);
        int32_t w = pop_i64(e);
        int32_t s = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wrs(%%v%d, %%v%d, %%v%d, %%v%d)\n", f, s, w, l);
    } else if (strcmp(name, "wrr") == 0) {
        int32_t w = pop_i64(e);
        int32_t r = pop_f64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wrr(%%v%d, %%v%d, %%v%d)\n", f, r, w);
    } else if (strcmp(name, "wrf") == 0) {
        int32_t fr = pop_i64(e);
        int32_t w = pop_i64(e);
        int32_t r = pop_f64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wrf(%%v%d, %%v%d, %%v%d, %%v%d)\n", f, r, w, fr);
    } else if (strcmp(name, "wln") == 0) {
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wln(%%v%d)\n", f);
    } else if (strcmp(name, "pag") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_pag(%%v%d)\n", f);
    } else if (strcmp(name, "rln") == 0) {
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rln(%%v%d)\n", f);
    } else if (strcmp(name, "rdi") == 0) {
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rdi(%%v%d, %%v%d)\n", f, dst);
    } else if (strcmp(name, "rib") == 0) {
        int32_t mx = pop_i64(e);
        int32_t mn = pop_i64(e);
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rib(%%v%d, %%v%d, %%v%d, %%v%d)\n", f, dst, mn, mx);
    } else if (strcmp(name, "rdr") == 0) {
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rdr(%%v%d, %%v%d)\n", f, dst);
    } else if (strcmp(name, "rdc") == 0) {
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rdc(%%v%d, %%v%d)\n", f, dst);
    } else if (strcmp(name, "rcb") == 0) {
        int32_t mx = pop_i64(e);
        int32_t mn = pop_i64(e);
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rcb(%%v%d, %%v%d, %%v%d, %%v%d)\n", f, dst, mn, mx);
    } else if (strcmp(name, "get") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_get(%%v%d)\n", f);
    } else if (strcmp(name, "put") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_put(%%v%d)\n", f);
    } else if (strcmp(name, "rsf") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_rsf(%%v%d)\n", f);
    } else if (strcmp(name, "rwf") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_rwf(%%v%d)\n", f);
    } else if (strcmp(name, "eof") == 0) {
        int32_t f = pop_ptr(e);
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_eof(%%v%d)\n", r, f);
        push_slot(e, VK_I64, r);
    } else if (strcmp(name, "eln") == 0) {
        int32_t f = pop_ptr(e);
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_eln(%%v%d)\n", r, f);
        push_slot(e, VK_I64, r);
    } else if (strcmp(name, "fbv") == 0) {
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_fbv(%%v%d)\n", f);
    } else if (strcmp(name, "rsb") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_rsb(%%v%d)\n", f);
    } else if (strcmp(name, "rwb") == 0) {
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_rwb(%%v%d)\n", f);
    } else if (strcmp(name, "gbf") == 0) {
        int32_t sz = pop_i64(e);
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_gbf(%%v%d, %%v%d)\n", f, sz);
    } else if (strcmp(name, "pbf") == 0) {
        int32_t sz = pop_i64(e);
        int32_t f = pop_ptr(e);
        fprintf(e->out, "    call @__p5_pbf(%%v%d, %%v%d)\n", f, sz);
    } else if (strcmp(name, "fvb") == 0) {
        int32_t sz = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_fvb(%%v%d, %%v%d)\n", f, sz);
    } else if (strcmp(name, "efb") == 0) {
        int32_t f = pop_ptr(e);
        int32_t r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_efb(%%v%d)\n", r, f);
        push_slot(e, VK_I64, r);
    } else if (strcmp(name, "wbf") == 0) {
        int32_t len = pop_i64(e);
        int32_t src = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wbf(%%v%d, %%v%d, %%v%d)\n", f, src, len);
    } else if (strcmp(name, "wbi") == 0) {
        int32_t v = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wbi(%%v%d, %%v%d)\n", f, v);
    } else if (strcmp(name, "wbx") == 0) {
        int32_t v = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wbx(%%v%d, %%v%d)\n", f, v);
    } else if (strcmp(name, "wbr") == 0) {
        int32_t r = pop_f64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wbr(%%v%d, %%v%d)\n", f, r);
    } else if (strcmp(name, "wbc") == 0) {
        int32_t c = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wbc(%%v%d, %%v%d)\n", f, c);
    } else if (strcmp(name, "wbb") == 0) {
        int32_t b = pop_i64(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_wbb(%%v%d, %%v%d)\n", f, b);
    } else if (strcmp(name, "rbf") == 0) {
        int32_t len = pop_i64(e);
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rbf(%%v%d, %%v%d, %%v%d)\n", f, dst, len);
    } else if (strcmp(name, "rbr") == 0) {
        int32_t mx = pop_i64(e);
        int32_t mn = pop_i64(e);
        int32_t len = pop_i64(e);
        int32_t dst = pop_ptr(e);
        int32_t f = pop_ptr(e);
        push_slot(e, VK_PTR, f);
        fprintf(e->out, "    call @__p5_rbr(%%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                f, dst, len, mn, mx);
    } else if (strcmp(name, "new") == 0) {
        int32_t sz = pop_i64(e);
        int32_t dst = pop_ptr(e);
        int32_t ptr = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_new(%%v%d)\n", ptr, sz);
        fprintf(e->out, "    store.ptr %%v%d, %%v%d, align 1\n", ptr, dst);
    } else if (strcmp(name, "nwl") == 0) {
        int32_t sz = pop_i64(e);
        VSlot ntags_s = pop_raw(e);
        if (!ntags_s.is_const) die("nwl tag count must be constant");
        int64_t nt = ntags_s.const_val;
        for (int64_t k = 0; k < nt; k++) {
            int32_t tv = pop_i64(e);
            int32_t slot = emit_addr_offset(e, e->tag_buf_reg, k * 8);
            fprintf(e->out, "    store.i64 %%v%d, %%v%d, align 8\n", tv, slot);
        }
        int32_t dst = pop_ptr(e);
        int32_t ptr = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_nwl(%%v%d, %" PRId64 ", %%v%d)\n",
                ptr, sz, nt, e->tag_buf_reg);
        fprintf(e->out, "    store.ptr %%v%d, %%v%d, align 1\n", ptr, dst);
    } else if (strcmp(name, "dsp") == 0) {
        int32_t sz = pop_i64(e);
        int32_t ptr = pop_ptr(e);
        fprintf(e->out, "    call @__p5_dsp(%%v%d, %%v%d)\n", ptr, sz);
    } else if (strcmp(name, "dsl") == 0) {
        int32_t sz = pop_i64(e);
        VSlot ntags_s = pop_raw(e);
        if (!ntags_s.is_const) die("dsl tag count must be constant");
        int64_t nt = ntags_s.const_val;
        for (int64_t k = 0; k < nt; k++) {
            int32_t tv = pop_i64(e);
            int32_t slot = emit_addr_offset(e, e->tag_buf_reg, k * 8);
            fprintf(e->out, "    store.i64 %%v%d, %%v%d, align 8\n", tv, slot);
        }
        int32_t ptr = pop_ptr(e);
        fprintf(e->out, "    call @__p5_dsl(%%v%d, %%v%d, %" PRId64 ", %%v%d)\n",
                ptr, sz, nt, e->tag_buf_reg);
    } else if (strcmp(name, "sin") == 0) {
        int32_t x = pop_f64(e), r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_sin(%%v%d)\n", r, x);
        push_slot(e, VK_F64, r);
    } else if (strcmp(name, "cos") == 0) {
        int32_t x = pop_f64(e), r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_cos(%%v%d)\n", r, x);
        push_slot(e, VK_F64, r);
    } else if (strcmp(name, "exp") == 0) {
        int32_t x = pop_f64(e), r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_exp(%%v%d)\n", r, x);
        push_slot(e, VK_F64, r);
    } else if (strcmp(name, "log") == 0) {
        int32_t x = pop_f64(e), r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_log(%%v%d)\n", r, x);
        push_slot(e, VK_F64, r);
    } else if (strcmp(name, "sqt") == 0) {
        int32_t x = pop_f64(e), r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_sqt(%%v%d)\n", r, x);
        push_slot(e, VK_F64, r);
    } else if (strcmp(name, "atn") == 0) {
        int32_t x = pop_f64(e), r = fresh_reg(e);
        fprintf(e->out, "    %%v%d = call @__p5_atn(%%v%d)\n", r, x);
        push_slot(e, VK_F64, r);
    } else {
        fprintf(stderr, "p5_to_pir: unsupported csp '%s'\n", name);
        exit(1);
    }
}

static void emit_proc(FILE *out, const P5Module *m, const ProcInfo *pr, bool checks) {
    Emitter e;
    memset(&e, 0, sizeof(e));
    e.out = out;
    e.m = m;
    e.pr = pr;
    e.checks = checks;

    /* Collect local code labels in this proc and propagate stack state at label entry */
    size_t n_lbls = 0;
    for (size_t i = pr->start_idx + 1; i < pr->end_idx; i++) {
        if (m->insts[i].op == OP_LABEL) n_lbls++;
    }
    int64_t *lbl_ids = (int64_t *)xmalloc((n_lbls ? n_lbls : 1) * sizeof(int64_t));
    LblStack *lbl_st = (LblStack *)xmalloc((n_lbls ? n_lbls : 1) * sizeof(LblStack));
    memset(lbl_st, 0, (n_lbls ? n_lbls : 1) * sizeof(LblStack));
    size_t li = 0;
    for (size_t i = pr->start_idx + 1; i < pr->end_idx; i++) {
        if (m->insts[i].op == OP_LABEL) lbl_ids[li++] = m->insts[i].lbl;
    }

    int max_lbl_sp = 0;
    {
        ValKind sstk[16];
        int ssp = 0;
        int64_t smst[MAX_MST];
        int smst_sp = 0;
        bool sdead = false;
        for (int pass = 0; pass < 4; pass++) {
            ssp = 0;
            smst_sp = 0;
            sdead = false;
            bool changed = false;
            for (size_t i = pr->start_idx + 1; i < pr->end_idx; i++) {
                const Inst *in = &m->insts[i];
                if (in->in_xjp_table) continue;
                if (in->op == OP_LABEL) {
                    int idx = lbl_local_index(lbl_ids, n_lbls, in->lbl);
                    if (idx >= 0) {
                        if (!sdead && !lbl_st[idx].visited) {
                            lbl_st[idx].visited = true;
                            lbl_st[idx].sp = ssp;
                            for (int k = 0; k < ssp && k < 16; k++) lbl_st[idx].kinds[k] = sstk[k];
                            if (ssp > max_lbl_sp) max_lbl_sp = ssp;
                            changed = true;
                        }
                        if (lbl_st[idx].visited) {
                            ssp = lbl_st[idx].sp;
                            for (int k = 0; k < ssp && k < 16; k++) sstk[k] = lbl_st[idx].kinds[k];
                            sdead = false;
                        } else {
                            ssp = 0;
                            sdead = false;
                        }
                    }
                    continue;
                }
                if (sdead) continue;
                if (in->op == OP_UJP) {
                    int idx = lbl_local_index(lbl_ids, n_lbls, in->lbl);
                    if (idx >= 0 && !lbl_st[idx].visited) {
                        lbl_st[idx].visited = true;
                        lbl_st[idx].sp = ssp;
                        for (int k = 0; k < ssp && k < 16; k++) lbl_st[idx].kinds[k] = sstk[k];
                        if (ssp > max_lbl_sp) max_lbl_sp = ssp;
                        changed = true;
                    }
                    sdead = true;
                    continue;
                }
                if (in->op == OP_FJP || in->op == OP_TJP) {
                    sim_step(m, in, sstk, &ssp, smst, &smst_sp);
                    int idx = lbl_local_index(lbl_ids, n_lbls, in->lbl);
                    if (idx >= 0 && !lbl_st[idx].visited) {
                        lbl_st[idx].visited = true;
                        lbl_st[idx].sp = ssp;
                        for (int k = 0; k < ssp && k < 16; k++) lbl_st[idx].kinds[k] = sstk[k];
                        if (ssp > max_lbl_sp) max_lbl_sp = ssp;
                        changed = true;
                    }
                    continue;
                }
                if (in->op == OP_XJP || in->op == OP_UJC || in->op == OP_IPJ || in->op == OP_STP ||
                    in->op == OP_RETP || in->op == OP_RETI || in->op == OP_RETR ||
                    in->op == OP_RETB || in->op == OP_RETC || in->op == OP_RETA || in->op == OP_RETX) {
                    sim_step(m, in, sstk, &ssp, smst, &smst_sp);
                    sdead = true;
                    continue;
                }
                sim_step(m, in, sstk, &ssp, smst, &smst_sp);
            }
            if (!changed) break;
        }
    }

    collect_promo_locals(&e, m, pr);

    const char *nw_attr = m->has_any_ipj ? "" : ", nounwind";
    fprintf(out, ".proc @p5_L%" PRId64 " (%%sl: ptr, %%args: ptr noalias, %%nargs: i64, %%ret_out: ptr noalias) : void, cc \"internal\"%s\n",
            pr->entry_label, nw_attr);
    fprintf(out, "entry:\n");

    int32_t frame_reg = fresh_reg(&e);
    int64_t total_frame = pr->frame_neg + 8;
    fprintf(out, "    %%v%d = alloca array(%" PRId64 ", i8), align 8\n", frame_reg, total_frame);
    fprintf(out, "    memset %%v%d, 0, %" PRId64 ", align 8\n", frame_reg, total_frame);
    e.mp_reg = fresh_reg(&e);
    fprintf(out, "    %%v%d = ptr_add.i64 %%v%d, %" PRId64 "\n", e.mp_reg, frame_reg, pr->frame_neg);

    /* Store static link at mp - 8 */
    int32_t sl_slot = fresh_reg(&e);
    fprintf(out, "    %%v%d = ptr_add.i64 %%v%d, -8\n", sl_slot, e.mp_reg);
    fprintf(out, "    store.ptr %%sl, %%v%d, align 8\n", sl_slot);

    /* Allocate stack spill slots if any label in this proc is entered with sp > 0 */
    if (max_lbl_sp > 0) {
        e.has_spills = true;
        int lim = max_lbl_sp < 16 ? max_lbl_sp : 16;
        for (int k = 0; k < lim; k++) {
            e.spill_i64[k] = fresh_reg(&e);
            e.spill_f64[k] = fresh_reg(&e);
            e.spill_ptr[k] = fresh_reg(&e);
            fprintf(out, "    %%v%d = alloca i64, align 8\n", e.spill_i64[k]);
            fprintf(out, "    %%v%d = alloca f64, align 8\n", e.spill_f64[k]);
            fprintf(out, "    %%v%d = alloca ptr, align 8\n", e.spill_ptr[k]);
        }
    }

    /* Allocate call/set/tag scratch pools in entry block */
    if (pr->uses_calls) {
        int64_t asz = pr->max_call_args > 8 ? pr->max_call_args : 8;
        e.call_args_reg = fresh_reg(&e);
        e.call_ret_reg = fresh_reg(&e);
        fprintf(out, "    %%v%d = alloca array(%" PRId64 ", i8), align 8\n", e.call_args_reg, asz);
        fprintf(out, "    %%v%d = alloca array(256, i8), align 8\n", e.call_ret_reg);
    }
    if (pr->uses_sets) {
        e.set_pool_reg = fresh_reg(&e);
        fprintf(out, "    %%v%d = alloca array(1024, i8), align 8\n", e.set_pool_reg);
    }
    e.proc_pool_reg = fresh_reg(&e);
    fprintf(out, "    %%v%d = alloca array(256, i8), align 8\n", e.proc_pool_reg);
    if (pr->uses_tags) {
        e.tag_buf_reg = fresh_reg(&e);
        fprintf(out, "    %%v%d = alloca array(512, i8), align 8\n", e.tag_buf_reg);
    }

    /* Dedicated unescaped scalar allocas for non-escaped locals (enables mem2reg + disjoint alias proofs) */
    for (int k = 0; k < e.n_promos; k++) {
        if (!e.promos[k].eligible) continue;
        e.promos[k].alloca_reg = fresh_reg(&e);
        const char *ty = (e.promos[k].kind == 'i') ? "i64, align 8" :
                         (e.promos[k].kind == 'r') ? "f64, align 8" :
                         (e.promos[k].kind == 'a') ? "ptr, align 8" : "i8, align 1";
        fprintf(out, "    %%v%d = alloca %s\n", e.promos[k].alloca_reg, ty);
    }

    /* Copy incoming arguments into [mp - 56 - nargs .. mp - 57] */
    int32_t has_args = fresh_reg(&e);
    fprintf(out, "    %%v%d = cmp_gt_s.i64 %%nargs, 0\n", has_args);
    fprintf(out, "    br %%v%d, copy_args, body_start\n", has_args);
    fprintf(out, "copy_args:\n");
    int32_t neg_na = fresh_reg(&e);
    int32_t aoff = fresh_reg(&e);
    int32_t adst = fresh_reg(&e);
    fprintf(out, "    %%v%d = sub.i64 0, %%nargs\n", neg_na);
    fprintf(out, "    %%v%d = add.i64 -56, %%v%d\n", aoff, neg_na);
    fprintf(out, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", adst, e.mp_reg, aoff);
    fprintf(out, "    memcpy %%v%d, %%args, %%nargs, align 1\n", adst);
    fprintf(out, "    jmp body_start\n");
    fprintf(out, "body_start:\n");

    /* Initialize promoted scalar allocas (from incoming param frame slot or zero constant) */
    for (int k = 0; k < e.n_promos; k++) {
        if (!e.promos[k].eligible) continue;
        int32_t areg = e.promos[k].alloca_reg;
        bool may_be_param = pr->addr_taken || (e.promos[k].off >= -56 - pr->max_in_args);
        if (!may_be_param) {
            if (e.promos[k].kind == 'i') {
                fprintf(out, "    store.i64 0, %%v%d, align 8\n", areg);
            } else if (e.promos[k].kind == 'r') {
                fprintf(out, "    store.f64 0.0, %%v%d, align 8\n", areg);
            } else if (e.promos[k].kind == 'a') {
                fprintf(out, "    store.ptr null, %%v%d, align 8\n", areg);
            } else {
                fprintf(out, "    store.i8 0, %%v%d, align 1\n", areg);
            }
        } else {
            int32_t src = emit_addr_offset(&e, e.mp_reg, e.promos[k].off);
            int32_t v = fresh_reg(&e);
            if (e.promos[k].kind == 'i') {
                fprintf(out, "    %%v%d = load.i64 %%v%d, align 1\n", v, src);
                fprintf(out, "    store.i64 %%v%d, %%v%d, align 8\n", v, areg);
            } else if (e.promos[k].kind == 'r') {
                fprintf(out, "    %%v%d = load.f64 %%v%d, align 1\n", v, src);
                fprintf(out, "    store.f64 %%v%d, %%v%d, align 8\n", v, areg);
            } else if (e.promos[k].kind == 'a') {
                fprintf(out, "    %%v%d = load.ptr %%v%d, align 1\n", v, src);
                fprintf(out, "    store.ptr %%v%d, %%v%d, align 8\n", v, areg);
            } else {
                fprintf(out, "    %%v%d = load.i8 %%v%d, align 1\n", v, src);
                fprintf(out, "    store.i8 %%v%d, %%v%d, align 1\n", v, areg);
            }
        }
    }

    e.blk_term = false;

    for (size_t i = pr->start_idx + 1; i < pr->end_idx; i++) {
        const Inst *in = &m->insts[i];
        if (in->in_xjp_table) continue;

        if (in->op == OP_LABEL) {
            /* Skip labels that only mark xjp tables */
            bool is_xjp_lbl = false;
            if (i + 1 < pr->end_idx && m->insts[i + 1].in_xjp_table) {
                is_xjp_lbl = true;
            }
            if (is_xjp_lbl) continue;
            if (!e.blk_term) {
                if (e.sp > 0 && e.has_spills) emit_spill_stack(&e);
                fprintf(out, "    jmp L%" PRId64 "\n", in->lbl);
            }
            fprintf(out, "L%" PRId64 ":\n", in->lbl);
            e.blk_term = false;
            e.sp = 0;
            int lidx = lbl_local_index(lbl_ids, n_lbls, in->lbl);
            if (lidx >= 0 && lbl_st[lidx].visited && lbl_st[lidx].sp > 0) {
                int nsp = lbl_st[lidx].sp < 16 ? lbl_st[lidx].sp : 16;
                for (int k = 0; k < nsp; k++) {
                    ValKind vk = lbl_st[lidx].kinds[k];
                    int32_t r = fresh_reg(&e);
                    if (vk == VK_I64) {
                        fprintf(out, "    %%v%d = load.i64 %%v%d, align 8\n", r, e.spill_i64[k]);
                    } else if (vk == VK_F64) {
                        fprintf(out, "    %%v%d = load.f64 %%v%d, align 8\n", r, e.spill_f64[k]);
                    } else {
                        fprintf(out, "    %%v%d = load.ptr %%v%d, align 8\n", r, e.spill_ptr[k]);
                    }
                    push_slot(&e, vk, r);
                }
            }
            continue;
        }

        /* Skip unreachable instructions after a terminator until the next label */
        if (e.blk_term) continue;

        switch (in->op) {
        case OP_ENTS:
        case OP_ENTE:
        case OP_ORD: case OP_ORDI: case OP_ORDB: case OP_ORDC: case OP_ORDX:
        case OP_CHR:
        case OP_VBE: case OP_WBE:
            break;

        case OP_WBS:
            /* leaves address on stack */
            break;

        case OP_VBS:
        case OP_INV:
            (void)pop_ptr(&e);
            break;

        /* Local/uplevel loads */
        case OP_LODI: case OP_LODA: case OP_LODR: case OP_LODS:
        case OP_LODB: case OP_LODC: case OP_LODX: {
            char k = (in->op == OP_LODI) ? 'i' : (in->op == OP_LODA) ? 'a' :
                     (in->op == OP_LODR) ? 'r' : (in->op == OP_LODS) ? 's' :
                     (in->op == OP_LODB) ? 'b' : (in->op == OP_LODC) ? 'c' : 'x';
            int pi_loc = (in->p == 0 && k != 's') ? find_promo(&e, in->q, k) : -1;
            if (pi_loc >= 0) {
                int32_t areg = e.promos[pi_loc].alloca_reg;
                if (k == 'i') {
                    int32_t r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.i64 %%v%d, align 8\n", r, areg);
                    push_slot(&e, VK_I64, r);
                } else if (k == 'a') {
                    int32_t r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.ptr %%v%d, align 8\n", r, areg);
                    push_slot(&e, VK_PTR, r);
                } else if (k == 'r') {
                    int32_t r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.f64 %%v%d, align 8\n", r, areg);
                    push_slot(&e, VK_F64, r);
                } else {
                    int32_t b = fresh_reg(&e), r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.i8 %%v%d, align 1\n", b, areg);
                    fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, b);
                    push_slot(&e, VK_I64, r);
                }
            } else {
                emit_load_typed(&e, emit_addr_offset(&e, emit_base_ptr(&e, in->p), in->q), k);
            }
            break;
        }

        /* Global loads */
        case OP_LDOI: case OP_LDOA: case OP_LDOR: case OP_LDOS:
        case OP_LDOB: case OP_LDOC: case OP_LDOX: {
            int32_t g = fresh_reg(&e);
            fprintf(out, "    %%v%d = addr @p5_globals\n", g);
            int32_t a = emit_addr_offset(&e, g, in->q);
            char k = (in->op == OP_LDOI) ? 'i' : (in->op == OP_LDOA) ? 'a' :
                     (in->op == OP_LDOR) ? 'r' : (in->op == OP_LDOS) ? 's' :
                     (in->op == OP_LDOB) ? 'b' : (in->op == OP_LDOC) ? 'c' : 'x';
            emit_load_typed(&e, a, k);
            break;
        }

        /* Local/uplevel stores */
        case OP_STRI: case OP_STRA: case OP_STRR: case OP_STRS:
        case OP_STRB: case OP_STRC: case OP_STRX: {
            char k = (in->op == OP_STRI) ? 'i' : (in->op == OP_STRA) ? 'a' :
                     (in->op == OP_STRR) ? 'r' : (in->op == OP_STRS) ? 's' :
                     (in->op == OP_STRB) ? 'b' : (in->op == OP_STRC) ? 'c' : 'x';
            int pi_loc = (in->p == 0 && k != 's') ? find_promo(&e, in->q, k) : -1;
            if (pi_loc >= 0) {
                int32_t areg = e.promos[pi_loc].alloca_reg;
                if (k == 'i') {
                    int32_t v = pop_i64(&e);
                    fprintf(out, "    store.i64 %%v%d, %%v%d, align 8\n", v, areg);
                } else if (k == 'a') {
                    int32_t v = pop_ptr(&e);
                    fprintf(out, "    store.ptr %%v%d, %%v%d, align 8\n", v, areg);
                } else if (k == 'r') {
                    int32_t v = pop_f64(&e);
                    fprintf(out, "    store.f64 %%v%d, %%v%d, align 8\n", v, areg);
                } else {
                    int32_t v = pop_i64(&e), b = fresh_reg(&e);
                    fprintf(out, "    %%v%d = trunc.i8 %%v%d\n", b, v);
                    fprintf(out, "    store.i8 %%v%d, %%v%d, align 1\n", b, areg);
                }
            } else {
                emit_store_typed(&e, emit_addr_offset(&e, emit_base_ptr(&e, in->p), in->q), k);
            }
            break;
        }

        /* Global stores */
        case OP_SROI: case OP_SROA: case OP_SROR: case OP_SROS:
        case OP_SROB: case OP_SROC: case OP_SROX: {
            int32_t g = fresh_reg(&e);
            fprintf(out, "    %%v%d = addr @p5_globals\n", g);
            int32_t a = emit_addr_offset(&e, g, in->q);
            char k = (in->op == OP_SROI) ? 'i' : (in->op == OP_SROA) ? 'a' :
                     (in->op == OP_SROR) ? 'r' : (in->op == OP_SROS) ? 's' :
                     (in->op == OP_SROB) ? 'b' : (in->op == OP_SROC) ? 'c' : 'x';
            emit_store_typed(&e, a, k);
            break;
        }

        /* Address loads */
        case OP_LDA:
            push_slot(&e, VK_PTR, emit_addr_offset(&e, emit_base_ptr(&e, in->p), in->q));
            break;
        case OP_LAO: {
            int32_t g = fresh_reg(&e);
            fprintf(out, "    %%v%d = addr @p5_globals\n", g);
            push_slot(&e, VK_PTR, emit_addr_offset(&e, g, in->q));
            break;
        }
        case OP_LCA: {
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = addr @p5_str_%d\n", r, in->str_id);
            push_slot(&e, VK_PTR, r);
            break;
        }

        /* Indirect loads */
        case OP_INDI: case OP_INDA: case OP_INDR: case OP_INDS:
        case OP_INDB: case OP_INDC: case OP_INDX: {
            int32_t base = pop_ptr(&e);
            int32_t a = emit_addr_offset(&e, base, in->q);
            char k = (in->op == OP_INDI) ? 'i' : (in->op == OP_INDA) ? 'a' :
                     (in->op == OP_INDR) ? 'r' : (in->op == OP_INDS) ? 's' :
                     (in->op == OP_INDB) ? 'b' : (in->op == OP_INDC) ? 'c' : 'x';
            emit_load_typed(&e, a, k);
            break;
        }

        /* Indirect stores */
        case OP_STOI: {
            int32_t v = pop_i64(&e), a = pop_ptr(&e);
            fprintf(out, "    store.i64 %%v%d, %%v%d, align 1\n", v, a);
            break;
        }
        case OP_STOA: {
            int32_t v = pop_ptr(&e), a = pop_ptr(&e);
            fprintf(out, "    store.ptr %%v%d, %%v%d, align 1\n", v, a);
            break;
        }
        case OP_STOR: {
            int32_t v = pop_f64(&e), a = pop_ptr(&e);
            fprintf(out, "    store.f64 %%v%d, %%v%d, align 1\n", v, a);
            break;
        }
        case OP_STOB: case OP_STOC: case OP_STOX: {
            int32_t v = pop_i64(&e), a = pop_ptr(&e);
            int32_t b = fresh_reg(&e);
            fprintf(out, "    %%v%d = trunc.i8 %%v%d\n", b, v);
            fprintf(out, "    store.i8 %%v%d, %%v%d, align 1\n", b, a);
            break;
        }
        case OP_STOS: {
            int32_t src = pop_set(&e), a = pop_ptr(&e);
            fprintf(out, "    memcpy %%v%d, %%v%d, 32, align 1\n", a, src);
            break;
        }

        /* Constants */
        case OP_LDCI:
        case OP_LDCB:
        case OP_LDCC:
            push_i64_const(&e, in->q);
            break;
        case OP_LDCN: {
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = const.ptr null\n", r);
            push_slot(&e, VK_PTR, r);
            break;
        }
        case OP_LDCR: {
            uint64_t bits = 0;
            memcpy(&bits, &in->rval, sizeof(bits));
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = const.f64 f64:0x%016" PRIx64 "\n", r, bits);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_LDCS: {
            int32_t src = fresh_reg(&e);
            fprintf(out, "    %%v%d = addr @p5_set_%d\n", src, in->str_id);
            int32_t slot = alloc_set_slot(&e);
            fprintf(out, "    memcpy %%v%d, %%v%d, 32, align 8\n", slot, src);
            push_slot(&e, VK_SET, slot);
            break;
        }

        /* Integer & real arithmetic */
        case OP_ADI: {
            int32_t b = pop_i64(&e), a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = add.i64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_SBI: {
            int32_t b = pop_i64(&e), a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = sub.i64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_MPI: {
            int32_t b = pop_i64(&e), a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = mul.i64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_DVI: {
            int32_t b = pop_i64(&e), a = pop_i64(&e);
            if (e.checks) {
                int32_t z = fresh_reg(&e);
                fprintf(out, "    %%v%d = cmp_eq.i64 %%v%d, 0\n", z, b);
                emit_trap_if(&e, z, 2);
            }
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = div_s.i64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_MOD: {
            /* ISO 7185: b <= 0 is an error; result is always in 0..b-1 */
            int32_t b = pop_i64(&e), a = pop_i64(&e);
            if (e.checks) {
                int32_t bad = fresh_reg(&e);
                fprintf(out, "    %%v%d = cmp_le_s.i64 %%v%d, 0\n", bad, b);
                emit_trap_if(&e, bad, 3);
            }
            int32_t rem = fresh_reg(&e);
            int32_t neg = fresh_reg(&e);
            int32_t adj = fresh_reg(&e);
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = rem_s.i64 %%v%d, %%v%d\n", rem, a, b);
            fprintf(out, "    %%v%d = cmp_lt_s.i64 %%v%d, 0\n", neg, rem);
            fprintf(out, "    %%v%d = add.i64 %%v%d, %%v%d\n", adj, rem, b);
            fprintf(out, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", r, neg, adj, rem);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_NGI: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = neg.i64 %%v%d\n", r, a);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_ABI: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = abs.i64 %%v%d\n", r, a);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_SQI: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = mul.i64 %%v%d, %%v%d\n", r, a, a);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_ODD: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = and.i64 %%v%d, 1\n", r, a);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_AND: {
            int32_t b = pop_i64(&e), a = pop_i64(&e);
            int32_t ba = fresh_reg(&e), bb = fresh_reg(&e), bc = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", ba, a);
            fprintf(out, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", bb, b);
            fprintf(out, "    %%v%d = and.i8 %%v%d, %%v%d\n", bc, ba, bb);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, bc);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_IOR: {
            int32_t b = pop_i64(&e), a = pop_i64(&e);
            int32_t ba = fresh_reg(&e), bb = fresh_reg(&e), bc = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", ba, a);
            fprintf(out, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", bb, b);
            fprintf(out, "    %%v%d = or.i8 %%v%d, %%v%d\n", bc, ba, bb);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, bc);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_NOT: {
            int32_t a = pop_i64(&e);
            int32_t b = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = cmp_eq.i64 %%v%d, 0\n", b, a);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, b);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_INCI: case OP_INCB: case OP_INCC: case OP_INCX: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = add.i64 %%v%d, %" PRId64 "\n", r, a, in->q);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_DECI: case OP_DECB: case OP_DECC: case OP_DECX: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = sub.i64 %%v%d, %" PRId64 "\n", r, a, in->q);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_INCA: {
            int32_t a = pop_ptr(&e);
            push_slot(&e, VK_PTR, emit_addr_offset(&e, a, in->q));
            break;
        }
        case OP_ADR: {
            int32_t b = pop_f64(&e), a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fadd.f64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_SBR: {
            int32_t b = pop_f64(&e), a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fsub.f64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_MPR: {
            int32_t b = pop_f64(&e), a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fmul.f64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_DVR: {
            int32_t b = pop_f64(&e), a = pop_f64(&e);
            if (e.checks) {
                int32_t z = fresh_reg(&e);
                fprintf(out, "    %%v%d = fcmp_oeq.f64 %%v%d, 0.0\n", z, b);
                emit_trap_if(&e, z, 2);
            }
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fdiv.f64 %%v%d, %%v%d\n", r, a, b);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_NGR: {
            int32_t a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fneg.f64 %%v%d\n", r, a);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_ABR: {
            int32_t a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fabs.f64 %%v%d\n", r, a);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_SQR: {
            int32_t a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = fmul.f64 %%v%d, %%v%d\n", r, a, a);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_FLT: {
            int32_t a = pop_i64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = sitofp.f64 %%v%d\n", r, a);
            push_slot(&e, VK_F64, r);
            break;
        }
        case OP_FLO: {
            int32_t rtop = pop_f64(&e);
            int32_t isec = pop_i64(&e);
            int32_t fsec = fresh_reg(&e);
            fprintf(out, "    %%v%d = sitofp.f64 %%v%d\n", fsec, isec);
            push_slot(&e, VK_F64, fsec);
            push_slot(&e, VK_F64, rtop);
            break;
        }
        case OP_TRC: {
            int32_t a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = call @__p5_trunc(%%v%d)\n", r, a);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_RND: {
            int32_t a = pop_f64(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = call @__p5_round(%%v%d)\n", r, a);
            push_slot(&e, VK_I64, r);
            break;
        }

        /* Indexing, memory copy, pack/unpack */
        case OP_IXA: {
            int32_t idx = pop_i64(&e);
            int32_t base = pop_ptr(&e);
            int32_t off = idx;
            if (in->q != 1) {
                off = fresh_reg(&e);
                fprintf(out, "    %%v%d = mul.i64 %%v%d, %" PRId64 "\n", off, idx, in->q);
            }
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", r, base, off);
            push_slot(&e, VK_PTR, r);
            break;
        }
        case OP_MOV: {
            int32_t src = pop_ptr(&e), dst = pop_ptr(&e);
            if (in->q > 0) {
                fprintf(out, "    memcpy %%v%d, %%v%d, %" PRId64 ", align 1\n", dst, src, in->q);
            }
            break;
        }
        case OP_PCK: {
            int32_t a3 = pop_ptr(&e);
            int32_t a2 = pop_i64(&e);
            int32_t a1 = pop_ptr(&e);
            if (e.checks) {
                int32_t end = fresh_reg(&e), bad = fresh_reg(&e);
                fprintf(out, "    %%v%d = add.i64 %%v%d, %" PRId64 "\n", end, a2, in->q);
                fprintf(out, "    %%v%d = cmp_gt_s.i64 %%v%d, %" PRId64 "\n", bad, end, in->q1);
                emit_trap_if(&e, bad, 10);
            }
            int32_t src = fresh_reg(&e);
            fprintf(out, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", src, a1, a2);
            if (in->q > 0) {
                fprintf(out, "    memcpy %%v%d, %%v%d, %" PRId64 ", align 1\n", a3, src, in->q);
            }
            break;
        }
        case OP_UPK: {
            int32_t a3 = pop_i64(&e);
            int32_t a2 = pop_ptr(&e);
            int32_t a1 = pop_ptr(&e);
            if (e.checks) {
                int32_t end = fresh_reg(&e), bad = fresh_reg(&e);
                fprintf(out, "    %%v%d = add.i64 %%v%d, %" PRId64 "\n", end, a3, in->q);
                fprintf(out, "    %%v%d = cmp_gt_s.i64 %%v%d, %" PRId64 "\n", bad, end, in->q1);
                emit_trap_if(&e, bad, 10);
            }
            int32_t dst = fresh_reg(&e);
            fprintf(out, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dst, a2, a3);
            if (in->q > 0) {
                fprintf(out, "    memcpy %%v%d, %%v%d, %" PRId64 ", align 1\n", dst, a1, in->q);
            }
            break;
        }

        /* 256-bit Sets */
        case OP_SGS: {
            int32_t v = pop_i64(&e);
            int32_t slot = alloc_set_slot(&e);
            fprintf(out, "    call @__p5_set_elem_p(%%v%d, %%v%d)\n", slot, v);
            push_slot(&e, VK_SET, slot);
            break;
        }
        case OP_RGS: {
            int32_t hi = pop_i64(&e), lo = pop_i64(&e);
            int32_t slot = alloc_set_slot(&e);
            fprintf(out, "    call @__p5_set_range_p(%%v%d, %%v%d, %%v%d)\n", slot, lo, hi);
            push_slot(&e, VK_SET, slot);
            break;
        }
        case OP_UNI: {
            int32_t b = pop_set(&e), a = pop_set(&e);
            int32_t slot = alloc_set_slot(&e);
            fprintf(out, "    call @__p5_set_union_p(%%v%d, %%v%d, %%v%d)\n", slot, a, b);
            push_slot(&e, VK_SET, slot);
            break;
        }
        case OP_INT: {
            int32_t b = pop_set(&e), a = pop_set(&e);
            int32_t slot = alloc_set_slot(&e);
            fprintf(out, "    call @__p5_set_inter_p(%%v%d, %%v%d, %%v%d)\n", slot, a, b);
            push_slot(&e, VK_SET, slot);
            break;
        }
        case OP_DIF: {
            int32_t b = pop_set(&e), a = pop_set(&e);
            int32_t slot = alloc_set_slot(&e);
            fprintf(out, "    call @__p5_set_diff_p(%%v%d, %%v%d, %%v%d)\n", slot, a, b);
            push_slot(&e, VK_SET, slot);
            break;
        }
        case OP_INN: {
            int32_t s = pop_set(&e), v = pop_i64(&e);
            int32_t r = fresh_reg(&e);
            fprintf(out, "    %%v%d = call @__p5_set_in_p(%%v%d, %%v%d)\n", r, v, s);
            push_slot(&e, VK_I64, r);
            break;
        }

        /* Comparisons */
        case OP_EQUA: case OP_NEQA: {
            int32_t b = pop_ptr(&e), a = pop_ptr(&e);
            int32_t c = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = %s.ptr %%v%d, %%v%d\n",
                    c, (in->op == OP_EQUA) ? "cmp_eq" : "cmp_ne", a, b);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, c);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_EQUI: case OP_EQUB: case OP_EQUC:
        case OP_NEQI: case OP_NEQB: case OP_NEQC:
        case OP_GEQI: case OP_GEQB: case OP_GEQC:
        case OP_GRTI: case OP_GRTB: case OP_GRTC:
        case OP_LEQI: case OP_LEQB: case OP_LEQC:
        case OP_LESI: case OP_LESB: case OP_LESC: {
            const char *cmp = "cmp_eq";
            if (in->op == OP_NEQI || in->op == OP_NEQB || in->op == OP_NEQC) cmp = "cmp_ne";
            else if (in->op == OP_GEQI || in->op == OP_GEQB || in->op == OP_GEQC) cmp = "cmp_ge_s";
            else if (in->op == OP_GRTI || in->op == OP_GRTB || in->op == OP_GRTC) cmp = "cmp_gt_s";
            else if (in->op == OP_LEQI || in->op == OP_LEQB || in->op == OP_LEQC) cmp = "cmp_le_s";
            else if (in->op == OP_LESI || in->op == OP_LESB || in->op == OP_LESC) cmp = "cmp_lt_s";
            int32_t b = pop_i64(&e), a = pop_i64(&e);
            int32_t c = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = %s.i64 %%v%d, %%v%d\n", c, cmp, a, b);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, c);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_EQUR: case OP_NEQR: case OP_GEQR: case OP_GRTR: case OP_LEQR: case OP_LESR: {
            const char *cmp = "fcmp_oeq";
            if (in->op == OP_NEQR) cmp = "fcmp_une";
            else if (in->op == OP_GEQR) cmp = "fcmp_oge";
            else if (in->op == OP_GRTR) cmp = "fcmp_ogt";
            else if (in->op == OP_LEQR) cmp = "fcmp_ole";
            else if (in->op == OP_LESR) cmp = "fcmp_olt";
            int32_t b = pop_f64(&e), a = pop_f64(&e);
            int32_t c = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = %s.f64 %%v%d, %%v%d\n", c, cmp, a, b);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, c);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_EQUS: case OP_NEQS: case OP_GEQS: case OP_LEQS: {
            const char *fn = (in->op == OP_EQUS) ? "__p5_set_eq_p" :
                             (in->op == OP_NEQS) ? "__p5_set_ne_p" :
                             (in->op == OP_GEQS) ? "__p5_set_ge_p" : "__p5_set_le_p";
            int32_t b = pop_set(&e), a = pop_set(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = call @%s(%%v%d, %%v%d)\n", r, fn, a, b);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_GRTS: case OP_LESS:
            fprintf(out, "    call @__p5_trap_code(0)\n    trap\n");
            e.blk_term = true;
            break;
        case OP_EQUM: case OP_NEQM: case OP_GEQM: case OP_GRTM: case OP_LEQM: case OP_LESM: {
            const char *cmp = (in->op == OP_EQUM) ? "cmp_eq" :
                              (in->op == OP_NEQM) ? "cmp_ne" :
                              (in->op == OP_GEQM) ? "cmp_ge_s" :
                              (in->op == OP_GRTM) ? "cmp_gt_s" :
                              (in->op == OP_LEQM) ? "cmp_le_s" : "cmp_lt_s";
            int32_t b = pop_ptr(&e), a = pop_ptr(&e);
            int32_t d = fresh_reg(&e), c = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = call @__p5_cmp_mem(%%v%d, %%v%d, %" PRId64 ")\n", d, a, b, in->q);
            fprintf(out, "    %%v%d = %s.i64 %%v%d, 0\n", c, cmp, d);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, c);
            push_slot(&e, VK_I64, r);
            break;
        }

        /* Stack manipulation */
        case OP_DMP:
            (void)pop_raw(&e);
            break;
        case OP_SWP: {
            VSlot top = pop_raw(&e);
            VSlot sec = pop_raw(&e);
            e.stk[e.sp++] = top;
            e.stk[e.sp++] = sec;
            break;
        }
        case OP_DUPI: case OP_DUPA: case OP_DUPR: case OP_DUPS: case OP_DUPB: case OP_DUPC: {
            if (e.sp <= 0) die("dup on empty stack");
            VSlot s = e.stk[e.sp - 1];
            if (s.kind == VK_SET) {
                int32_t nslot = alloc_set_slot(&e);
                fprintf(out, "    memcpy %%v%d, %%v%d, 32, align 8\n", nslot, s.reg);
                push_slot(&e, VK_SET, nslot);
            } else {
                if (e.sp >= MAX_VSTK) die("stack overflow on dup");
                e.stk[e.sp++] = s;
            }
            break;
        }

        /* Control flow */
        case OP_UJP:
            if (e.sp > 0 && e.has_spills) emit_spill_stack(&e);
            fprintf(out, "    jmp L%" PRId64 "\n", in->lbl);
            e.blk_term = true;
            break;
        case OP_FJP: {
            int32_t v = pop_i64(&e);
            if (e.sp > 0 && e.has_spills) emit_spill_stack(&e);
            int32_t c = fresh_reg(&e);
            int32_t fall = fresh_blk(&e);
            fprintf(out, "    %%v%d = cmp_eq.i64 %%v%d, 0\n", c, v);
            fprintf(out, "    br %%v%d, L%" PRId64 ", B%d\n", c, in->lbl, fall);
            fprintf(out, "B%d:\n", fall);
            break;
        }
        case OP_TJP: {
            int32_t v = pop_i64(&e);
            if (e.sp > 0 && e.has_spills) emit_spill_stack(&e);
            int32_t c = fresh_reg(&e);
            int32_t fall = fresh_blk(&e);
            fprintf(out, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", c, v);
            fprintf(out, "    br %%v%d, L%" PRId64 ", B%d\n", c, in->lbl, fall);
            fprintf(out, "B%d:\n", fall);
            break;
        }
        case OP_UJC:
            fprintf(out, "    call @__p5_trap_code(5)\n    trap\n");
            e.blk_term = true;
            break;
        case OP_XJP: {
            int32_t idx = pop_i64(&e);
            int32_t ujc_blk = fresh_blk(&e);
            int32_t tidx = m->labels.code_inst[in->lbl];
            fprintf(out, "    switch.i64 %%v%d, UJC%d\n", idx, ujc_blk);
            if (tidx >= 0) {
                int64_t ci = 0;
                for (size_t k = (size_t)tidx + 1; k < pr->end_idx && m->insts[k].in_xjp_table; k++, ci++) {
                    if (m->insts[k].op == OP_UJP) {
                        fprintf(out, "        .case %" PRId64 ", L%" PRId64 "\n", ci, m->insts[k].lbl);
                    }
                }
            }
            fprintf(out, "    .endswitch\n");
            fprintf(out, "UJC%d:\n", ujc_blk);
            fprintf(out, "    call @__p5_trap_code(5)\n    trap\n");
            e.blk_term = true;
            break;
        }
        case OP_IPJ: {
            int32_t tf = emit_base_ptr(&e, in->p);
            int32_t exn = fresh_reg(&e);
            fprintf(out, "    %%v%d = call @__p5_ipj_make(%%v%d, %" PRId64 ")\n", exn, tf, in->lbl);
            fprintf(out, "    resume %%v%d\n", exn);
            e.blk_term = true;
            break;
        }
        case OP_STP:
            fprintf(out, "    ret\n");
            e.blk_term = true;
            break;

        /* Calls & procedural parameters */
        case OP_LPA: {
            int32_t sl = emit_base_ptr(&e, in->p);
            int32_t fn = fresh_reg(&e);
            int32_t slot = alloc_proc_slot(&e);
            int32_t sl_dst = emit_addr_offset(&e, slot, 8);
            fprintf(out, "    %%v%d = addr @p5_L%" PRId64 "\n", fn, in->lbl);
            fprintf(out, "    store.ptr %%v%d, %%v%d, align 8\n", fn, slot);
            fprintf(out, "    store.ptr %%v%d, %%v%d, align 8\n", sl, sl_dst);
            push_slot(&e, VK_PROC, slot);
            break;
        }
        case OP_LIP: {
            int32_t src = emit_addr_offset(&e, emit_base_ptr(&e, in->p), in->q);
            int32_t slot = alloc_proc_slot(&e);
            fprintf(out, "    memcpy %%v%d, %%v%d, 16, align 1\n", slot, src);
            push_slot(&e, VK_PROC, slot);
            break;
        }
        case OP_MST: {
            if (e.mst_sp >= MAX_MST) die("mst stack overflow");
            int32_t sl = emit_base_ptr(&e, in->p);
            int64_t rsz = (in->lbl >= 0 && (size_t)in->lbl < m->labels.cap && m->labels.const_set[in->lbl])
                              ? m->labels.const_vals[in->lbl]
                              : 0;
            e.mst[e.mst_sp].sl_reg = sl;
            e.mst[e.mst_sp].res_size = rsz;
            e.mst_sp++;
            break;
        }
        case OP_CUP: {
            if (e.mst_sp <= 0) die("cup without matching mst");
            MstEntry me = e.mst[--e.mst_sp];
            emit_pack_call_args(&e, in->p);
            if (pr->has_ipj_target) {
                int32_t cont = fresh_blk(&e);
                fprintf(out, "    invoke @p5_L%" PRId64 "(%%v%d, %%v%d, %" PRId64 ", %%v%d), then C%d, unwind ipj_lpad(exn)\n",
                        in->lbl, me.sl_reg, e.call_args_reg, in->p, e.call_ret_reg, cont);
                fprintf(out, "C%d:\n", cont);
            } else {
                fprintf(out, "    call @p5_L%" PRId64 "(%%v%d, %%v%d, %" PRId64 ", %%v%d)\n",
                        in->lbl, me.sl_reg, e.call_args_reg, in->p, e.call_ret_reg);
            }
            if (me.res_size > 0) {
                ProcInfo *callee = find_proc_by_entry((P5Module *)m, in->lbl);
                RetKind rk = callee ? callee->ret_kind : RET_I64;
                if (rk == RET_F64) {
                    int32_t r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.f64 %%v%d, align 8\n", r, e.call_ret_reg);
                    push_slot(&e, VK_F64, r);
                } else if (rk == RET_PTR) {
                    int32_t r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.ptr %%v%d, align 8\n", r, e.call_ret_reg);
                    push_slot(&e, VK_PTR, r);
                } else {
                    int32_t r = fresh_reg(&e);
                    fprintf(out, "    %%v%d = load.i64 %%v%d, align 8\n", r, e.call_ret_reg);
                    push_slot(&e, VK_I64, r);
                }
            }
            break;
        }
        case OP_CIP: {
            if (e.mst_sp <= 0) die("cip without matching mst");
            MstEntry me = e.mst[--e.mst_sp];
            int32_t desc = pop_ptr(&e);
            int32_t fn_ptr = fresh_reg(&e);
            int32_t sl_addr = emit_addr_offset(&e, desc, 8);
            int32_t sl_ptr = fresh_reg(&e);
            fprintf(out, "    %%v%d = load.ptr %%v%d, align 1\n", fn_ptr, desc);
            fprintf(out, "    %%v%d = load.ptr %%v%d, align 1\n", sl_ptr, sl_addr);
            emit_pack_call_args(&e, in->q);
            int32_t rslot = emit_addr_offset(&e, e.call_ret_reg, (int64_t)((e.ret_pool_idx++ & 31) * 8));
            if (pr->has_ipj_target) {
                int32_t cont = fresh_blk(&e);
                fprintf(out, "    invoke_indirect @sig_p5_proc, %%v%d(%%v%d, %%v%d, %" PRId64 ", %%v%d), then C%d, unwind ipj_lpad(exn)\n",
                        fn_ptr, sl_ptr, e.call_args_reg, in->q, rslot, cont);
                fprintf(out, "C%d:\n", cont);
            } else {
                fprintf(out, "    call_indirect @sig_p5_proc, %%v%d(%%v%d, %%v%d, %" PRId64 ", %%v%d)\n",
                        fn_ptr, sl_ptr, e.call_args_reg, in->q, rslot);
            }
            if (me.res_size > 0) {
                push_slot(&e, VK_RETBUF, rslot);
            }
            break;
        }
        case OP_CSP:
            emit_csp(&e, in->csp_name);
            break;

        /* Returns */
        case OP_RETP:
            fprintf(out, "    ret\n");
            e.blk_term = true;
            break;
        case OP_RETI: {
            int32_t v = fresh_reg(&e);
            fprintf(out, "    %%v%d = load.i64 %%v%d, align 8\n", v, e.mp_reg);
            fprintf(out, "    store.i64 %%v%d, %%ret_out, align 8\n", v);
            fprintf(out, "    ret\n");
            e.blk_term = true;
            break;
        }
        case OP_RETR: {
            int32_t v = fresh_reg(&e);
            fprintf(out, "    %%v%d = load.f64 %%v%d, align 8\n", v, e.mp_reg);
            fprintf(out, "    store.f64 %%v%d, %%ret_out, align 8\n", v);
            fprintf(out, "    ret\n");
            e.blk_term = true;
            break;
        }
        case OP_RETA: {
            int32_t v = fresh_reg(&e);
            fprintf(out, "    %%v%d = load.ptr %%v%d, align 8\n", v, e.mp_reg);
            fprintf(out, "    store.ptr %%v%d, %%ret_out, align 8\n", v);
            fprintf(out, "    ret\n");
            e.blk_term = true;
            break;
        }
        case OP_RETB: case OP_RETC: case OP_RETX: {
            int32_t b = fresh_reg(&e), v = fresh_reg(&e);
            fprintf(out, "    %%v%d = load.i8 %%v%d, align 1\n", b, e.mp_reg);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", v, b);
            fprintf(out, "    store.i64 %%v%d, %%ret_out, align 8\n", v);
            fprintf(out, "    ret\n");
            e.blk_term = true;
            break;
        }

        /* Runtime Checks */
        case OP_CHKI: case OP_CHKB: case OP_CHKC: case OP_CHKX: {
            if (e.checks) {
                VSlot top = e.stk[e.sp - 1];
                int32_t v = slot_as_i64(&e, top);
                int32_t c1 = fresh_reg(&e), c2 = fresh_reg(&e), bad = fresh_reg(&e);
                fprintf(out, "    %%v%d = cmp_lt_s.i64 %%v%d, %" PRId64 "\n", c1, v, in->q);
                fprintf(out, "    %%v%d = cmp_gt_s.i64 %%v%d, %" PRId64 "\n", c2, v, in->q1);
                fprintf(out, "    %%v%d = or.i8 %%v%d, %%v%d\n", bad, c1, c2);
                emit_trap_if(&e, bad, 1);
            }
            break;
        }
        case OP_CHKA: case OP_CKLA: {
            if (e.checks && in->q != 0) {
                VSlot top = e.stk[e.sp - 1];
                int32_t p = slot_as_ptr(&e, top);
                int32_t c = fresh_reg(&e);
                fprintf(out, "    %%v%d = cmp_eq.ptr %%v%d, null\n", c, p);
                emit_trap_if(&e, c, 6);
            }
            break;
        }
        case OP_CHKS: {
            if (e.checks) {
                int32_t s = slot_as_set(&e, e.stk[e.sp - 1]);
                fprintf(out, "    call @__p5_set_chk_p(%%v%d, %" PRId64 ", %" PRId64 ")\n", s, in->q, in->q1);
            }
            break;
        }
        case OP_CKS:
            push_i64_const(&e, 0);
            break;
        case OP_CKVI: case OP_CKVX: case OP_CKVB: case OP_CKVC: {
            int32_t acc = pop_i64(&e);
            int32_t tag = pop_i64(&e);
            push_slot(&e, VK_I64, tag);
            int32_t eq = fresh_reg(&e), nz = fresh_reg(&e), ok = fresh_reg(&e), r = fresh_reg(&e);
            fprintf(out, "    %%v%d = cmp_eq.i64 %%v%d, %" PRId64 "\n", eq, tag, in->q);
            fprintf(out, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", nz, acc);
            fprintf(out, "    %%v%d = or.i8 %%v%d, %%v%d\n", ok, eq, nz);
            fprintf(out, "    %%v%d = zext.i64 %%v%d\n", r, ok);
            push_slot(&e, VK_I64, r);
            break;
        }
        case OP_CKE: {
            int32_t ok = pop_i64(&e);
            (void)pop_i64(&e);
            if (e.checks) {
                int32_t bad = fresh_reg(&e);
                fprintf(out, "    %%v%d = cmp_eq.i64 %%v%d, 0\n", bad, ok);
                emit_trap_if(&e, bad, 8);
            }
            break;
        }
        case OP_CTA: {
            if (e.checks) {
                int32_t val = slot_as_i64(&e, e.stk[e.sp - 1]);
                int32_t ptr = slot_as_ptr(&e, e.stk[e.sp - 2]);
                int32_t vt = fresh_reg(&e);
                fprintf(out, "    %%v%d = addr @p5_vtab_%" PRId64 "\n", vt, in->lbl);
                fprintf(out, "    call @__p5_cta(%%v%d, %" PRId64 ", %" PRId64 ", %%v%d, %%v%d)\n",
                        ptr, in->q, in->q1, val, vt);
            }
            break;
        }
        case OP_CTP: {
            if (e.checks) {
                int32_t ptr = slot_as_ptr(&e, e.stk[e.sp - 1]);
                fprintf(out, "    call @__p5_ctp(%%v%d)\n", ptr);
            }
            break;
        }
        case OP_IVTI: case OP_IVTX: case OP_IVTB: case OP_IVTC:
        case OP_CVBI: case OP_CVBX: case OP_CVBB: case OP_CVBC:
            /* Leaves (ad, val) on stack; bounds already checked by chki/chkx/chkb/chkc */
            break;

        case OP_LABEL:
        case OP_INVALID:
            break;
        }
    }

    if (!e.blk_term) {
        fprintf(out, "    ret\n");
    }

    if (pr->has_ipj_target) {
        fprintf(out, "ipj_lpad (%%exn: ptr):\n");
        int32_t tf = fresh_reg(&e);
        int32_t mine = fresh_reg(&e);
        fprintf(out, "    %%v%d = call @__p5_ipj_frame(%%exn)\n", tf);
        fprintf(out, "    %%v%d = cmp_eq.ptr %%v%d, %%v%d\n", mine, tf, e.mp_reg);
        fprintf(out, "    br %%v%d, ipj_disp, ipj_rethrow\n", mine);
        fprintf(out, "ipj_disp:\n");
        int32_t lid = fresh_reg(&e);
        fprintf(out, "    %%v%d = call @__p5_ipj_label(%%exn)\n", lid);
        fprintf(out, "    switch.i64 %%v%d, ipj_rethrow\n", lid);
        for (size_t k = 0; k < pr->n_ipj_labels; k++) {
            fprintf(out, "        .case %" PRId64 ", L%" PRId64 "\n",
                    pr->ipj_labels[k], pr->ipj_labels[k]);
        }
        fprintf(out, "    .endswitch\n");
        fprintf(out, "ipj_rethrow:\n");
        fprintf(out, "    resume %%exn\n");
    }

    fprintf(out, ".endproc\n\n");
    free(lbl_ids);
    free(lbl_st);
}

static void emit_pir_module(FILE *out, const P5Module *m, const char *target, bool checks) {
    fprintf(out, "; Generated by p5-pir (Pascal-P5 ISO/IEC 7185 -> PIR v1.0.0 HIR)\n");
    if (target && target[0]) {
        fprintf(out, ".target \"%s\"\n", target);
    }
    fprintf(out, "\n.sig @sig_p5_proc (ptr, ptr noalias, i64, ptr noalias) : void, cc \"internal\"%s\n\n",
            m->has_any_ipj ? "" : ", nounwind");

    /* Runtime extern declarations */
    fprintf(out, ".proc extern @__p5_init (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_fini () : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_trap_code (%%p0: i64) : void, cc \"c\", noreturn, nounwind\n");
    fprintf(out, ".proc extern @__p5_ipj_make (%%p0: ptr, %%p1: i64) : ptr, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_ipj_frame (%%p0: ptr) : ptr, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_ipj_label (%%p0: ptr) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_cmp_mem (%%p0: ptr, %%p1: ptr, %%p2: i64) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_new (%%p0: i64) : ptr, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_nwl (%%p0: i64, %%p1: i64, %%p2: ptr) : ptr, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_dsp (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_dsl (%%p0: ptr, %%p1: i64, %%p2: i64, %%p3: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_cta (%%p0: ptr, %%p1: i64, %%p2: i64, %%p3: i64, %%p4: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_ctp (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_set_elem_p (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_set_range_p (%%p0: ptr, %%p1: i64, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_set_union_p (%%p0: ptr, %%p1: ptr, %%p2: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_set_inter_p (%%p0: ptr, %%p1: ptr, %%p2: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_set_diff_p (%%p0: ptr, %%p1: ptr, %%p2: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_set_in_p (%%p0: i64, %%p1: ptr) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_set_eq_p (%%p0: ptr, %%p1: ptr) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_set_ne_p (%%p0: ptr, %%p1: ptr) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_set_le_p (%%p0: ptr, %%p1: ptr) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_set_ge_p (%%p0: ptr, %%p1: ptr) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_set_chk_p (%%p0: ptr, %%p1: i64, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rsf (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rwf (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_get (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_put (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_fbv (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_eof (%%p0: ptr) : i64, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_eln (%%p0: ptr) : i64, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rln (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wln (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_pag (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wri (%%p0: ptr, %%p1: i64, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wrc (%%p0: ptr, %%p1: i64, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wrb (%%p0: ptr, %%p1: i64, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wrs (%%p0: ptr, %%p1: ptr, %%p2: i64, %%p3: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wrr (%%p0: ptr, %%p1: f64, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wrf (%%p0: ptr, %%p1: f64, %%p2: i64, %%p3: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rdi (%%p0: ptr, %%p1: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rib (%%p0: ptr, %%p1: ptr, %%p2: i64, %%p3: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rdr (%%p0: ptr, %%p1: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rdc (%%p0: ptr, %%p1: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rcb (%%p0: ptr, %%p1: ptr, %%p2: i64, %%p3: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rsb (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rwb (%%p0: ptr) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_gbf (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_pbf (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_fvb (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_efb (%%p0: ptr) : i64, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wbf (%%p0: ptr, %%p1: ptr, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wbi (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wbx (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wbr (%%p0: ptr, %%p1: f64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wbc (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_wbb (%%p0: ptr, %%p1: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rbf (%%p0: ptr, %%p1: ptr, %%p2: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_rbr (%%p0: ptr, %%p1: ptr, %%p2: i64, %%p3: i64, %%p4: i64) : void, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_sin (%%p0: f64) : f64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_cos (%%p0: f64) : f64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_exp (%%p0: f64) : f64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_log (%%p0: f64) : f64, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_sqt (%%p0: f64) : f64, cc \"c\", nounwind\n");
    fprintf(out, ".proc extern @__p5_atn (%%p0: f64) : f64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_round (%%p0: f64) : i64, cc \"c\", readonly, nounwind\n");
    fprintf(out, ".proc extern @__p5_trunc (%%p0: f64) : i64, cc \"c\", readonly, nounwind\n\n");

    /* Globals data */
    int64_t gsz = m->gbsiz > 8 ? m->gbsiz : 8;
    gsz = (gsz + 7) & ~7LL;
    fprintf(out, ".data @p5_globals, array(%" PRId64 ", i8), align 8\n", gsz);
    fprintf(out, "    .zero %" PRId64 "\n", gsz);
    fprintf(out, ".enddata\n\n");

    /* String constants (.rodata) */
    for (size_t i = 0; i < m->n_strings; i++) {
        const StrConst *sc = &m->strings[i];
        int64_t n = sc->len > 0 ? sc->len : 1;
        fprintf(out, ".rodata @p5_str_%zu, align 1\n    .i8 ", i);
        for (int64_t j = 0; j < n; j++) {
            uint8_t b = (j < sc->len) ? sc->data[j] : 0;
            fprintf(out, "%s%u", j ? ", " : "", (unsigned)b);
        }
        fprintf(out, "\n.enddata\n");
    }
    if (m->n_strings > 0) fprintf(out, "\n");

    /* Set constants (.rodata) */
    for (size_t i = 0; i < m->n_set_consts; i++) {
        fprintf(out, ".rodata @p5_set_%zu, align 8\n    .i64 %" PRId64 ", %" PRId64 ", %" PRId64 ", %" PRId64 "\n.enddata\n",
                i, (int64_t)m->set_consts[i][0], (int64_t)m->set_consts[i][1],
                (int64_t)m->set_consts[i][2], (int64_t)m->set_consts[i][3]);
    }
    if (m->n_set_consts > 0) fprintf(out, "\n");

    /* Variant logical tables (.rodata) */
    for (size_t i = 0; i < m->n_vtabs; i++) {
        const VTab *vt = &m->vtabs[i];
        fprintf(out, ".rodata @p5_vtab_%" PRId64 ", align 8\n    .i64 ", vt->label);
        for (size_t j = 0; j < vt->count; j++) {
            fprintf(out, "%s%" PRId64, j ? ", " : "", vt->vals[j]);
        }
        fprintf(out, "\n.enddata\n");
    }
    if (m->n_vtabs > 0) fprintf(out, "\n");

    /* Emit every P5 procedure */
    for (size_t i = 0; i < m->n_procs; i++) {
        emit_proc(out, m, &m->procs[i], checks);
    }

    /* Emit C @main entrypoint */
    fprintf(out, ".proc export @main () : i32, cc \"c\"\n");
    fprintf(out, "entry:\n");
    fprintf(out, "    %%g = addr @p5_globals\n");
    fprintf(out, "    call @__p5_init(%%g, %" PRId64 ")\n", gsz);
    if (m->main_entry_label >= 0) {
        fprintf(out, "    %%null_p = const.ptr null\n");
        fprintf(out, "    call @p5_L%" PRId64 "(%%null_p, %%null_p, 0, %%null_p)\n",
                m->main_entry_label);
    }
    fprintf(out, "    call @__p5_fini()\n");
    fprintf(out, "    ret 0\n");
    fprintf(out, ".endproc\n");
}

static void free_module(P5Module *m) {
    free(m->insts);
    free(m->main_insts);
    for (size_t i = 0; i < m->n_strings; i++) free(m->strings[i].data);
    free(m->strings);
    for (size_t i = 0; i < m->n_vtabs; i++) free(m->vtabs[i].vals);
    free(m->vtabs);
    free(m->set_consts);
    for (size_t i = 0; i < m->n_procs; i++) free(m->procs[i].ipj_labels);
    free(m->procs);
    free(m->labels.const_vals);
    free(m->labels.const_set);
    free(m->labels.code_inst);
    free(m->labels.label_proc);
}

int p5_lower_file(const char *in_path, const char *out_path,
                  const char *target, bool checks) {
    FILE *in_fp = stdin;
    if (in_path) {
        in_fp = fopen(in_path, "rb");
        if (!in_fp) {
            perror(in_path);
            return 1;
        }
    }

    P5Module mod;
    memset(&mod, 0, sizeof(mod));
    parse_p5_file(in_fp, &mod);
    if (in_path) fclose(in_fp);

    analyze_module(&mod);

    FILE *out_fp = stdout;
    if (out_path) {
        out_fp = fopen(out_path, "wb");
        if (!out_fp) {
            perror(out_path);
            free_module(&mod);
            return 1;
        }
    }

    emit_pir_module(out_fp, &mod, target, checks);
    if (out_path) fclose(out_fp);

    free_module(&mod);
    return 0;
}

#ifdef P5_TO_PIR_STANDALONE
int main(int argc, char **argv) {
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *target = NULL;
    bool checks = true;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
        } else if (strcmp(argv[i], "--no-checks") == 0) {
            checks = false;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr, "Usage: p5_to_pir [--target=<triple>] [--no-checks] [-o <out.pir>] <input.p5>\n");
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "p5_to_pir: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            in_path = argv[i];
        }
    }

    return p5_lower_file(in_path, out_path, target, checks);
}
#endif
