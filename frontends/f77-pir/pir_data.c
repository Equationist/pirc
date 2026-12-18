/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pir_data.c -- Static DATA, EQUIVALENCE, and BLOCK DATA initializer emission for f77-pir.
 */

#include "defs.h"
#include "pir_emit.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern int uselonglong;

typedef struct PirDataItem {
    int64_t offset;
    size_t seq;
    int ftype;
    long long ival;
    char *sval[2];
    int64_t blank_count;
} PirDataItem;

typedef struct PirDataBuf {
    PirDataItem *items;
    size_t len;
    size_t cap;
} PirDataBuf;

typedef struct PirByteRun {
    FILE *out;
    char buf[256];
    long len;
} PirByteRun;

static int64_t checked_add_i64(int64_t a, int64_t b) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
        Fatal("pir_data: offset/size overflow");
    return a + b;
}

static int64_t checked_mul_i64(int64_t a, int64_t b) {
    if (a > 0 && b > 0 && a > INT64_MAX / b)
        Fatal("pir_data: size overflow");
    return a * b;
}

static void databuf_push(PirDataBuf *buf, PirDataItem it) {
    if (buf->len == buf->cap) {
        size_t ncap;
        PirDataItem *nitems;
        if (buf->cap > SIZE_MAX / 2 / sizeof(PirDataItem))
            Fatal("pir_data: out of memory");
        ncap = buf->cap ? buf->cap * 2 : 64;
        nitems = (PirDataItem *)realloc(buf->items, ncap * sizeof(PirDataItem));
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

/* Read a horizontal-whitespace-delimited token from the current line.
 * Returns a dynamically allocated NUL-terminated string, or NULL if no
 * token remains on the current line (newline or EOF reached first).
 * Calls Fatal() on allocation failure. */
static char *read_ws_token(FILE *fp) {
    size_t cap = 64;
    size_t len = 0;
    char *buf;
    int c;

    while ((c = getc(fp)) == ' ' || c == '\t')
        ;
    if (c == EOF || c == '\n' || c == '\r') {
        if (c != EOF) ungetc(c, fp);
        return NULL;
    }

    buf = (char *)malloc(cap);
    if (!buf) Fatal("pir_data: out of memory");

    do {
        if (len + 1 >= cap) {
            char *nbuf;
            if (cap > SIZE_MAX / 2) {
                free(buf);
                Fatal("pir_data: out of memory");
            }
            cap *= 2;
            nbuf = (char *)realloc(buf, cap);
            if (!nbuf) {
                free(buf);
                Fatal("pir_data: out of memory");
            }
            buf = nbuf;
        }
        buf[len++] = (char)c;
        c = getc(fp);
    } while (c != EOF && c != ' ' && c != '\t' && c != '\n' && c != '\r');

    if (c != EOF) ungetc(c, fp);
    buf[len] = '\0';
    return buf;
}

static int parse_ll_token(const char *tok, long long *out) {
    char *end = NULL;
    long long v;
    if (!tok || !tok[0]) return 0;
    errno = 0;
    v = strtoll(tok, &end, 10);
    if (errno == ERANGE || end == tok || *end != '\0')
        return 0;
    *out = v;
    return 1;
}

static int read_ll_token(FILE *fp, long long *out) {
    char *tok = read_ws_token(fp);
    int ok;
    if (!tok) return 0;
    ok = parse_ll_token(tok, out);
    free(tok);
    return ok;
}

/* Returns 1 on valid record, 0 on clean EOF, -1 on malformed record or I/O error. */
static int read_data_line(FILE *fp, char *varname, size_t vcap, PirDataItem *it) {
    int c;
    size_t k = 0;
    long long off_ll = 0;
    long long type_ll = 0;

    memset(it, 0, sizeof(*it));

    /* Skip leading whitespace/newlines */
    while ((c = getc(fp)) != EOF && (c == ' ' || c == '\t' || c == '\n' || c == '\r'))
        ;
    if (c == EOF) return ferror(fp) ? -1 : 0;

    /* Read varname up to whitespace */
    do {
        if (k + 1 >= vcap) return -1;
        varname[k++] = (char)c;
        c = getc(fp);
    } while (c != EOF && c != ' ' && c != '\t' && c != '\n' && c != '\r');
    varname[k] = '\0';
    if (c != EOF) ungetc(c, fp);

    if (!read_ll_token(fp, &off_ll) || !read_ll_token(fp, &type_ll))
        return -1;
    if (type_ll < INT_MIN || type_ll > INT_MAX)
        return -1;

    it->offset = (int64_t)off_ll;
    it->ftype = (int)type_ll;

    switch (it->ftype) {
        case TYINT1:
        case TYSHORT:
        case TYLONG:
#ifdef TYQUAD
        case TYQUAD:
#endif
        case TYLOGICAL1:
        case TYLOGICAL2:
        case TYLOGICAL: {
            long long v = 0;
            if (!read_ll_token(fp, &v)) return -1;
            it->ival = v;
            break;
        }
        case TYADDR: {
            char *tok = read_ws_token(fp);
            long long v = 0;
            if (!tok || tok[0] != 'L' || !parse_ll_token(tok + 1, &v)) {
                free(tok);
                return -1;
            }
            free(tok);
            it->ival = v;
            break;
        }
        case TYREAL:
        case TYDREAL: {
            it->sval[0] = read_ws_token(fp);
            if (!it->sval[0]) return -1;
            break;
        }
        case TYCOMPLEX:
        case TYDCOMPLEX: {
            it->sval[0] = read_ws_token(fp);
            it->sval[1] = read_ws_token(fp);
            if (!it->sval[0] || !it->sval[1]) {
                free(it->sval[0]);
                free(it->sval[1]);
                it->sval[0] = it->sval[1] = NULL;
                return -1;
            }
            break;
        }
        case TYCHAR: {
            long long ch = 0;
            if (!read_ll_token(fp, &ch)) return -1;
            it->ival = ch & 0xff;
            break;
        }
        case TYBLANK: {
            long long cnt = 0;
            if (!read_ll_token(fp, &cnt) || cnt < 0) return -1;
            it->blank_count = (int64_t)cnt;
            break;
        }
        default:
            return -1;
    }

    /* Consume remainder of line */
    while ((c = getc(fp)) != EOF && c != '\n')
        ;
    if (ferror(fp)) {
        free(it->sval[0]);
        free(it->sval[1]);
        it->sval[0] = it->sval[1] = NULL;
        return -1;
    }
    return 1;
}

static int64_t item_byte_size(const PirDataItem *it) {
    switch (it->ftype) {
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
        case TYADDR:
            return (int64_t)pir_ptr_size();
        default:
            return (it->ftype >= 0 && it->ftype < NTYPES && typesize[it->ftype] > 0)
                ? (int64_t)typesize[it->ftype]
                : 1;
    }
}

static int cmp_data_item(const void *a, const void *b) {
    const PirDataItem *ia = (const PirDataItem *)a;
    const PirDataItem *ib = (const PirDataItem *)b;
    if (ia->offset < ib->offset) return -1;
    if (ia->offset > ib->offset) return 1;
    if (ia->seq < ib->seq) return -1;
    if (ia->seq > ib->seq) return 1;
    return 0;
}

static void byterun_flush(PirByteRun *r) {
    if (r->len > 0) {
        fprintf(r->out, "    .bytes ");
        pir_emit_escaped_bytes(r->out, r->buf, r->len);
        fprintf(r->out, "\n");
        r->len = 0;
    }
}

static void byterun_push(PirByteRun *r, char ch) {
    if (r->len >= (long)sizeof(r->buf))
        byterun_flush(r);
    r->buf[r->len++] = ch;
}

static void byterun_push_spaces(PirByteRun *r, int64_t count) {
    while (count > 0) {
        int64_t avail = (int64_t)sizeof(r->buf) - r->len;
        int64_t chunk = count < avail ? count : avail;
        memset(r->buf + r->len, ' ', (size_t)chunk);
        r->len += (long)chunk;
        count -= chunk;
        if (r->len >= (long)sizeof(r->buf))
            byterun_flush(r);
    }
}

static void advance_to_offset(FILE *out, PirByteRun *br, int64_t *cur_off,
                              int64_t blank_end, int64_t target_off) {
    if (target_off <= *cur_off) return;
    if (blank_end > *cur_off) {
        int64_t bend = (blank_end < target_off) ? blank_end : target_off;
        byterun_push_spaces(br, bend - *cur_off);
        *cur_off = bend;
    }
    if (target_off > *cur_off) {
        byterun_flush(br);
        fprintf(out, "    .zero %" PRId64 "\n", target_off - *cur_off);
        *cur_off = target_off;
    }
}

static void emit_one_data_object(FILE *out, const char *varname, PirDataBuf *buf, int is_common_pass) {
    char sym[256];
    const char *linkage = "";
    int64_t total_bytes = 0;
    int align = pir_block_align();
    size_t i;
    int64_t cur_off = 0;
    int64_t blank_end = 0;
    int reported_overlap = 0;
    PirByteRun br;

    if (!varname[0] || buf->len == 0) return;

    /* data.c:dataname() prepends a sort-group digit:
     *   '0' -> "0v.<memno>" (local STGINIT)
     *   '1' -> "1q.<memno>" (STGEQUIV)
     *   '2' -> "2Q.<ext_idx>" (STGCOMMON) */
    if (varname[0] == '2' && varname[1] == 'Q' && varname[2] == '.') {
        long long ext_idx = 0;
        Extsym *ext;
        if (!parse_ll_token(varname + 3, &ext_idx)) return;
        if (ext_idx < 0 || ext_idx >= (long long)(nextext - extsymtab)) return;
        ext = &extsymtab[ext_idx];
        total_bytes = ext->maxleng > 0 ? (int64_t)ext->maxleng : 0;
        ext->extinit = 1;
        snprintf(sym, sizeof(sym), "%s", ext->cextname);
        linkage = "export ";
        align = pir_block_align();
    } else if (varname[0] == '1' && varname[1] == 'q' && varname[2] == '.') {
        long long memno_ll = 0;
        long long eqv_idx = 0;
        struct Equivblock *eqv;
        if (!parse_ll_token(varname + 3, &memno_ll)) return;
        eqv_idx = memno_ll - (long long)eqvstart;
        if (eqv_idx < 0 || eqv_idx >= (long long)nequiv) return;
        eqv = &eqvclass[eqv_idx];
        total_bytes = (int64_t)eqv->eqvtop - (int64_t)eqv->eqvbottom;
        snprintf(sym, sizeof(sym), "__f77_p%d_eqv_%d", pir_proc_seq, (int)eqv_idx);
        align = pir_block_align();
    } else if (varname[0] == '0' && varname[1] == 'v' && varname[2] == '.') {
        long long memno_ll = 0;
        Namep np = NULL;
        Addrp ap = NULL;
        int kind;
        if (!parse_ll_token(varname + 3, &memno_ll)) return;
        if (memno_ll < INT_MIN || memno_ll > INT_MAX) return;
        kind = find_init_var((int)memno_ll, &np, &ap);
        if (kind == 1 && np) {
            if (!np->visused && !np->vimpldovar) {
                warn1("local variable %s never used", np->fvarname);
            }
            total_bytes = (int64_t)pir_var_byte_size(np);
            align = pir_type_align(np->vtype);
            pir_format_proc_sym(sym, sizeof(sym), np->cvarname);
        } else if (kind == 2 && ap) {
            const char *nm = (ap->uname_tag == UNAM_IDENT) ? ap->user.ident
                           : (ap->uname_tag == UNAM_CHARP) ? ap->user.Charp
                           : "tmp";
            if (*nm == ' ') nm++;
            total_bytes = typesize[(int)ap->vtype];
            if (ap->vtype == TYCHAR && ap->vleng && ISICON(ap->vleng))
                total_bytes = (int64_t)ap->vleng->constblock.Const.ci;
            if (total_bytes < 0) total_bytes = 0;
            if (ap->ntempelt > 1)
                total_bytes = checked_mul_i64(total_bytes, (int64_t)ap->ntempelt);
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

    qsort(buf->items, buf->len, sizeof(PirDataItem), cmp_data_item);

    /* Ensure total_bytes covers all initialized items */
    for (i = 0; i < buf->len; i++) {
        int64_t sz = item_byte_size(&buf->items[i]);
        if (buf->items[i].offset >= 0 && sz > 0) {
            int64_t end = checked_add_i64(buf->items[i].offset, sz);
            if (end > total_bytes) total_bytes = end;
        }
    }
    if (total_bytes <= 0) total_bytes = 1;

    fprintf(out, ".data %s@%s, align %d\n", linkage, sym, align);

    br.out = out;
    br.len = 0;
    cur_off = 0;
    blank_end = 0;

    for (i = 0; i < buf->len; i++) {
        PirDataItem *it = &buf->items[i];
        int64_t sz = item_byte_size(it);

        if (it->offset < 0) {
            err("negative offset in DATA initialization");
            continue;
        }

        if (it->ftype == TYBLANK) {
            int64_t end;
            if (it->blank_count <= 0) continue;
            end = checked_add_i64(it->offset, it->blank_count);
            if (it->offset > cur_off) {
                advance_to_offset(out, &br, &cur_off, blank_end, it->offset);
            }
            if (end > blank_end) blank_end = end;
            continue;
        }

        if (it->offset < cur_off) {
            if (!reported_overlap) {
                err("overlapping initializations");
                reported_overlap = 1;
            }
            continue;
        }

        advance_to_offset(out, &br, &cur_off, blank_end, it->offset);

        if (it->ftype == TYCHAR) {
            byterun_push(&br, (char)(it->ival & 0xff));
            cur_off = checked_add_i64(cur_off, 1);
            continue;
        }

        byterun_flush(&br);

        switch (it->ftype) {
            case TYINT1:
            case TYLOGICAL1:
            case TYSHORT:
            case TYLOGICAL2:
            case TYLONG:
            case TYLOGICAL:
#ifdef TYQUAD
            case TYQUAD:
#endif
                pir_emit_int_data_item(out, it->ftype, it->ival);
                break;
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
                fprintf(out, "    .zero %" PRId64 "\n", sz);
                break;
        }
        cur_off = checked_add_i64(cur_off, sz);
    }

    advance_to_offset(out, &br, &cur_off, blank_end, total_bytes);
    byterun_flush(&br);
    fprintf(out, ".enddata\n\n");
}

void pir_emit_init_data(FILE **Infile, char *Inname, FILE *outfile, int is_common_pass) {
    FILE *sortfp;
    int status;
    int rc;
    char varname[128], cur_var[128];
    PirDataItem it;
    PirDataBuf buf;
    size_t seq = 0;

    if (!Infile || !*Infile) return;

    if (ferror(*Infile) || fclose(*Infile) != 0) {
        *Infile = NULL;
        Fatal("pir_emit_init_data: error writing initialization data");
    }
    *Infile = NULL;

    if ((status = dsort(Inname, sortfname)) != 0)
        fatali("sort failed, status %d", status);

    scrub(Inname);

    if ((sortfp = fopen(sortfname, textread)) == NULL)
        Fatal("pir_emit_init_data: couldn't open sorted initialization data");

    memset(&buf, 0, sizeof(buf));
    cur_var[0] = '\0';

    while ((rc = read_data_line(sortfp, varname, sizeof(varname), &it)) > 0) {
        if (strcmp(varname, cur_var) != 0) {
            if (cur_var[0]) {
                emit_one_data_object(outfile, cur_var, &buf, is_common_pass);
                databuf_clear(&buf);
            }
            snprintf(cur_var, sizeof(cur_var), "%s", varname);
        }
        it.seq = seq++;
        databuf_push(&buf, it);
    }
    if (rc < 0 || ferror(sortfp)) {
        databuf_clear(&buf);
        free(buf.items);
        fclose(sortfp);
        scrub(sortfname);
        Fatal("pir_emit_init_data: malformed or unreadable initialization data");
    }
    if (cur_var[0]) {
        emit_one_data_object(outfile, cur_var, &buf, is_common_pass);
        databuf_clear(&buf);
    }

    free(buf.items);
    if (fclose(sortfp) != 0) {
        scrub(sortfname);
        Fatal("pir_emit_init_data: error closing sorted initialization data");
    }
    scrub(sortfname);
}
