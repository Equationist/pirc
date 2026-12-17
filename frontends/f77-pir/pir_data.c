/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pir_data.c -- Static DATA, EQUIVALENCE, and BLOCK DATA initializer emission for f77-pir.
 */

#include "defs.h"
#include "pir_emit.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern int uselonglong;

typedef struct PirDataItem {
    long offset;
    int type;
    long long ival;
    double dval[2];
    char *sval[2];
    int has_str;
    long blank_count;
} PirDataItem;

typedef struct PirDataBuf {
    PirDataItem *items;
    size_t len;
    size_t cap;
} PirDataBuf;

static void databuf_push(PirDataBuf *buf, PirDataItem it) {
    if (buf->len == buf->cap) {
        size_t ncap = buf->cap ? buf->cap * 2 : 64;
        PirDataItem *nitems = (PirDataItem *)realloc(buf->items, ncap * sizeof(PirDataItem));
        if (!nitems) Fatal("pir_data: out of memory");
        buf->items = nitems;
        buf->cap = ncap;
    }
    buf->items[buf->len++] = it;
}

static void databuf_clear(PirDataBuf *buf) {
    size_t i;
    for (i = 0; i < buf->len; i++) {
        free(buf->items[i].sval[0]);
        free(buf->items[i].sval[1]);
    }
    buf->len = 0;
}

static int find_init_var(int memno, Namep *out_np, Addrp *out_ap) {
    struct Hashentry *entry;
    chainp cp;
    extern chainp new_vars;

    *out_np = NULL;
    *out_ap = NULL;

    for (entry = hashtab; entry < lasthash; ++entry) {
        Namep np = entry->varp;
        if (np && np->vstg == STGINIT && np->vardesc.varno == memno) {
            *out_np = np;
            return 1;
        }
    }
    for (cp = new_vars; cp; cp = cp->nextp) {
        Addrp ap = (Addrp)cp->datap;
        if (ap && ap->vstg == STGINIT && ap->memno == memno) {
            *out_ap = ap;
            return 2;
        }
    }
    return 0;
}

static int read_data_line(FILE *fp, char *varname, size_t vcap, long *out_off, int *out_type, PirDataItem *it) {
    char tok0[128], tok1[128];
    int c;
    size_t k = 0;

    memset(it, 0, sizeof(*it));
    /* Skip leading whitespace/newlines */
    while ((c = getc(fp)) != EOF && (c == ' ' || c == '\t' || c == '\n' || c == '\r'))
        ;
    if (c == EOF) return 0;

    /* Read varname up to whitespace */
    do {
        if (k + 1 < vcap) varname[k++] = (char)c;
        c = getc(fp);
    } while (c != EOF && c != ' ' && c != '\t' && c != '\n' && c != '\r');
    varname[k] = '\0';

    if (fscanf(fp, "%ld %d", out_off, out_type) != 2)
        return 0;

    it->offset = *out_off;
    it->type = *out_type;

    switch (*out_type) {
        case TYINT1:
        case TYSHORT:
        case TYLONG:
        case TYLOGICAL1:
        case TYLOGICAL2:
        case TYLOGICAL:
        case TYADDR: {
            long v = 0;
            if (fscanf(fp, "%ld", &v) != 1) return 0;
            it->ival = (long long)v;
            break;
        }
#ifdef TYQUAD
        case TYQUAD: {
            long long v = 0;
            if (fscanf(fp, "%lld", &v) != 1) return 0;
            it->ival = v;
            break;
        }
#endif
        case TYREAL:
        case TYDREAL: {
            if (fscanf(fp, "%127s", tok0) != 1) return 0;
            it->sval[0] = strdup(tok0);
            it->has_str = 1;
            break;
        }
        case TYCOMPLEX:
        case TYDCOMPLEX: {
            if (fscanf(fp, "%127s %127s", tok0, tok1) != 2) return 0;
            it->sval[0] = strdup(tok0);
            it->sval[1] = strdup(tok1);
            it->has_str = 1;
            break;
        }
        case TYCHAR: {
            int ch = 0;
            if (fscanf(fp, "%d", &ch) != 1) return 0;
            it->ival = ch & 0xff;
            break;
        }
        case TYBLANK: {
            long cnt = 0;
            if (fscanf(fp, "%ld", &cnt) != 1) return 0;
            it->blank_count = cnt;
            break;
        }
        default: {
            /* Consume rest of line */
            while ((c = getc(fp)) != EOF && c != '\n')
                ;
            break;
        }
    }
    /* Consume remainder of line */
    while ((c = getc(fp)) != EOF && c != '\n')
        ;
    return 1;
}

static long item_byte_size(const PirDataItem *it) {
    switch (it->type) {
        case TYINT1:
        case TYLOGICAL1:
        case TYCHAR:
            return 1;
        case TYBLANK:
            return it->blank_count;
        case TYSHORT:
        case TYLOGICAL2:
            return 2;
        case TYLONG:
        case TYLOGICAL:
            return uselonglong ? 8 : 4;
#ifdef TYQUAD
        case TYQUAD:
            return 8;
#endif
        case TYREAL:
            return 4;
        case TYDREAL:
            return 8;
        case TYCOMPLEX:
            return 8;
        case TYDCOMPLEX:
            return 16;
        default:
            return 1;
    }
}

static void emit_one_data_object(FILE *out, const char *varname, PirDataBuf *buf, int is_common_pass) {
    char sym[256];
    const char *linkage = "";
    long total_bytes = 0;
    int align = 8;
    size_t i;
    long cur_off = 0;

    if (!varname[0] || buf->len == 0) return;

    /* data.c:dataname() prepends a sort-group digit:
     *   '0' -> "0v.<memno>" (local STGINIT)
     *   '1' -> "1q.<memno>" (STGEQUIV)
     *   '2' -> "2Q.<ext_idx>" (STGCOMMON) */
    if (varname[0] == '2' && varname[1] == 'Q' && varname[2] == '.') {
        int ext_idx = atoi(varname + 3);
        Extsym *ext = &extsymtab[ext_idx];
        total_bytes = ext->maxleng;
        ext->extinit = 1;
        if (total_bytes <= 0) {
            for (i = 0; i < buf->len; i++) {
                long end = buf->items[i].offset + item_byte_size(&buf->items[i]);
                if (end > total_bytes) total_bytes = end;
            }
        }
        snprintf(sym, sizeof(sym), "%s", ext->cextname);
        linkage = "export ";
        align = 8;
    } else if (varname[0] == '1' && varname[1] == 'q' && varname[2] == '.') {
        int memno = atoi(varname + 3);
        int eqv_idx = memno - eqvstart;
        struct Equivblock *eqv;
        if (eqv_idx < 0 || eqv_idx >= nequiv) return;
        eqv = &eqvclass[eqv_idx];
        total_bytes = eqv->eqvtop - eqv->eqvbottom;
        snprintf(sym, sizeof(sym), "__f77_p%d_eqv_%d", pir_proc_seq, eqv_idx);
        align = 8;
    } else if (varname[0] == '0' && varname[1] == 'v' && varname[2] == '.') {
        int memno = atoi(varname + 3);
        Namep np = NULL;
        Addrp ap = NULL;
        int kind = find_init_var(memno, &np, &ap);
        if (kind == 1 && np) {
            if (!np->visused && !np->vimpldovar) {
                warn1("local variable %s never used", np->fvarname);
            }
            total_bytes = pir_var_byte_size(np);
            align = pir_type_align(np->vtype);
            pir_format_proc_sym(sym, sizeof(sym), np->cvarname);
        } else if (kind == 2 && ap) {
            const char *nm = (ap->uname_tag == UNAM_IDENT) ? ap->user.ident
                           : (ap->uname_tag == UNAM_CHARP) ? ap->user.Charp
                           : "tmp";
            if (*nm == ' ') nm++;
            total_bytes = typesize[(int)ap->vtype];
            if (ap->vtype == TYCHAR && ap->vleng && ISICON(ap->vleng))
                total_bytes = ap->vleng->constblock.Const.ci;
            if (ap->ntempelt > 1) total_bytes *= ap->ntempelt;
            align = pir_type_align(ap->vtype);
            pir_format_proc_sym(sym, sizeof(sym), nm);
        } else {
            return;
        }
    } else {
        return;
    }

    (void)is_common_pass;
    if (pir_is_global_emitted(sym)) return;
    pir_mark_global_emitted(sym);

    /* Ensure total_bytes covers all initialized items */
    for (i = 0; i < buf->len; i++) {
        long end = buf->items[i].offset + item_byte_size(&buf->items[i]);
        if (end > total_bytes) total_bytes = end;
    }
    if (total_bytes <= 0) total_bytes = 1;

    fprintf(out, ".data %s@%s, align %d\n", linkage, sym, align);

    cur_off = 0;
    for (i = 0; i < buf->len; i++) {
        PirDataItem *it = &buf->items[i];
        long sz = item_byte_size(it);

        if (it->offset < cur_off) {
            /* Overlapping DATA initializer (duplicate offset); skip safely */
            continue;
        }
        if (it->offset > cur_off) {
            fprintf(out, "    .zero %ld\n", it->offset - cur_off);
            cur_off = it->offset;
        }

        if (it->type == TYCHAR || it->type == TYBLANK) {
            /* Coalesce consecutive contiguous byte/blank runs */
            char cbuf[256];
            long clen = 0;
            size_t j = i;
            while (j < buf->len && buf->items[j].offset == cur_off &&
                   (buf->items[j].type == TYCHAR || buf->items[j].type == TYBLANK)) {
                if (buf->items[j].type == TYCHAR) {
                    if (clen >= (long)sizeof(cbuf)) {
                        fprintf(out, "    .bytes ");
                        pir_emit_escaped_bytes(out, cbuf, clen);
                        fprintf(out, "\n");
                        clen = 0;
                    }
                    cbuf[clen++] = (char)(buf->items[j].ival & 0xff);
                    cur_off += 1;
                } else {
                    long bcnt = buf->items[j].blank_count;
                    while (bcnt > 0) {
                        if (clen >= (long)sizeof(cbuf)) {
                            fprintf(out, "    .bytes ");
                            pir_emit_escaped_bytes(out, cbuf, clen);
                            fprintf(out, "\n");
                            clen = 0;
                        }
                        cbuf[clen++] = ' ';
                        cur_off += 1;
                        bcnt--;
                    }
                }
                j++;
            }
            if (clen > 0) {
                fprintf(out, "    .bytes ");
                pir_emit_escaped_bytes(out, cbuf, clen);
                fprintf(out, "\n");
            }
            i = j - 1;
            continue;
        }

        switch (it->type) {
            case TYINT1:
            case TYLOGICAL1:
                fprintf(out, "    .i8 %lld\n", it->ival);
                break;
            case TYSHORT:
            case TYLOGICAL2:
                fprintf(out, "    .i16 %lld\n", it->ival);
                break;
            case TYLONG:
            case TYLOGICAL:
                if (uselonglong)
                    fprintf(out, "    .i64 %lld\n", it->ival);
                else
                    fprintf(out, "    .i32 %lld\n", it->ival);
                break;
#ifdef TYQUAD
            case TYQUAD:
                fprintf(out, "    .i64 %lld\n", it->ival);
                break;
#endif
            case TYREAL:
                fprintf(out, "    .f32 ");
                pir_emit_float_lit(out, TYREAL, it->sval[0], 0.0);
                fprintf(out, "\n");
                break;
            case TYDREAL:
                fprintf(out, "    .f64 ");
                pir_emit_float_lit(out, TYDREAL, it->sval[0], 0.0);
                fprintf(out, "\n");
                break;
            case TYCOMPLEX:
                fprintf(out, "    .f32 ");
                pir_emit_float_lit(out, TYREAL, it->sval[0], 0.0);
                fprintf(out, ", ");
                pir_emit_float_lit(out, TYREAL, it->sval[1], 0.0);
                fprintf(out, "\n");
                break;
            case TYDCOMPLEX:
                fprintf(out, "    .f64 ");
                pir_emit_float_lit(out, TYDREAL, it->sval[0], 0.0);
                fprintf(out, ", ");
                pir_emit_float_lit(out, TYDREAL, it->sval[1], 0.0);
                fprintf(out, "\n");
                break;
            default:
                fprintf(out, "    .zero %ld\n", sz);
                break;
        }
        cur_off += sz;
    }

    if (cur_off < total_bytes) {
        fprintf(out, "    .zero %ld\n", total_bytes - cur_off);
    }
    fprintf(out, ".enddata\n\n");
}

void pir_emit_init_data(FILE **Infile, char *Inname, FILE *outfile, int is_common_pass) {
    FILE *sortfp;
    int status;
    char varname[128], cur_var[128];
    long offset = 0;
    int type = 0;
    PirDataItem it;
    PirDataBuf buf;

    if (!Infile || !*Infile) return;

    fclose(*Infile);
    *Infile = NULL;

    if ((status = dsort(Inname, sortfname)) != 0)
        fatali("sort failed, status %d", status);

    scrub(Inname);

    if ((sortfp = fopen(sortfname, textread)) == NULL)
        Fatal("pir_emit_init_data: couldn't open sorted initialization data");

    memset(&buf, 0, sizeof(buf));
    cur_var[0] = '\0';

    while (read_data_line(sortfp, varname, sizeof(varname), &offset, &type, &it)) {
        if (strcmp(varname, cur_var) != 0) {
            if (cur_var[0]) {
                emit_one_data_object(outfile, cur_var, &buf, is_common_pass);
                databuf_clear(&buf);
            }
            snprintf(cur_var, sizeof(cur_var), "%s", varname);
        }
        databuf_push(&buf, it);
    }
    if (cur_var[0]) {
        emit_one_data_object(outfile, cur_var, &buf, is_common_pass);
        databuf_clear(&buf);
    }

    free(buf.items);
    fclose(sortfp);
    scrub(sortfname);
}
