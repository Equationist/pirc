/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Scientific benchmark aggregator & helper utility (zero Python dependencies):
 *   stats_report mainframe <results.tsv> [baseline]
 *   stats_report embedded <results.tsv> [baseline]
 *   stats_report embedded-frontends <results.tsv>
 *   stats_report elf32-code-bytes <object.o>
 *   stats_report time-binary <executable> [samples]
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_COLS 16
#define MAX_ROWS 4096
#define MAX_STR  128
#define MAX_COMP 32
#define MAX_KEYS 512

typedef struct {
    char cells[MAX_COLS][MAX_STR];
} Row;

typedef struct {
    char cols[MAX_COLS][MAX_STR];
    int n_cols;
    Row *rows;
    int n_rows;
    int cap_rows;
} Table;

static void table_free(Table *t) {
    free(t->rows);
    t->rows = NULL;
    t->n_rows = 0;
    t->cap_rows = 0;
}

static int table_col_idx(const Table *t, const char *name) {
    for (int i = 0; i < t->n_cols; ++i) {
        if (strcmp(t->cols[i], name) == 0) return i;
    }
    return -1;
}

static const char *row_get(const Table *t, const Row *r, int col_idx) {
    if (col_idx < 0 || col_idx >= t->n_cols) return "";
    return r->cells[col_idx];
}

static void strip_eol(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

static int split_tsv_line(const char *line, char out[MAX_COLS][MAX_STR]) {
    int c = 0;
    const char *p = line;
    while (c < MAX_COLS) {
        const char *tab = strchr(p, '\t');
        size_t len = tab ? (size_t)(tab - p) : strlen(p);
        if (len >= MAX_STR) len = MAX_STR - 1;
        memcpy(out[c], p, len);
        out[c][len] = '\0';
        c++;
        if (!tab) break;
        p = tab + 1;
    }
    return c;
}

static int table_load(Table *t, const char *path) {
    memset(t, 0, sizeof(*t));
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "stats_report: cannot open '%s': %s\n", path, strerror(errno));
        return 1;
    }
    char line[4096];
    int got_hdr = 0;
    while (fgets(line, (int)sizeof(line), f)) {
        strip_eol(line);
        if (line[0] == '\0' || line[0] == '#') continue;
        if (!got_hdr) {
            t->n_cols = split_tsv_line(line, t->cols);
            got_hdr = 1;
            continue;
        }
        if (t->n_rows >= t->cap_rows) {
            int ncap = t->cap_rows ? t->cap_rows * 2 : 128;
            Row *nr = (Row *)realloc(t->rows, (size_t)ncap * sizeof(Row));
            if (!nr) {
                fclose(f);
                table_free(t);
                return 1;
            }
            t->rows = nr;
            t->cap_rows = ncap;
        }
        memset(&t->rows[t->n_rows], 0, sizeof(Row));
        split_tsv_line(line, t->rows[t->n_rows].cells);
        t->n_rows++;
    }
    fclose(f);
    return 0;
}

typedef struct {
    double log_sum;
    int count;
} GeoAccum;

static void geo_add(GeoAccum *g, double v) {
    if (v > 0.0) {
        g->log_sum += log(v);
        g->count++;
    }
}

static int geo_val(const GeoAccum *g, double *out) {
    if (g->count <= 0) return 0;
    *out = exp(g->log_sum / (double)g->count);
    return 1;
}

static int find_or_add_str(char arr[][MAX_STR], int *n, int max_n, const char *s) {
    for (int i = 0; i < *n; ++i) {
        if (strcmp(arr[i], s) == 0) return i;
    }
    if (*n >= max_n) return -1;
    size_t len = strlen(s);
    if (len >= MAX_STR) len = MAX_STR - 1;
    memcpy(arr[*n], s, len);
    arr[*n][len] = '\0';
    return (*n)++;
}

static double parse_double(const char *s) {
    if (!s || !s[0]) return 0.0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s) return 0.0;
    return v;
}

/* ------------------------------------------------------------------------- */
/* Mode 1: mainframe                                                         */
/* ------------------------------------------------------------------------- */
static int summarize_mainframe(const char *tsv_path, const char *baseline_col) {
    Table t;
    if (table_load(&t, tsv_path) != 0) return 1;
    if (t.n_rows == 0) {
        printf("(no rows)\n");
        table_free(&t);
        return 0;
    }

    int c_bench  = table_col_idx(&t, "benchmark");
    int c_comp   = table_col_idx(&t, "compiler");
    int c_med    = table_col_idx(&t, "median_ms");
    int c_sz     = table_col_idx(&t, "code_bytes");
    int c_status = table_col_idx(&t, "status");

    char benches[MAX_KEYS][MAX_STR];
    int n_benches = 0;
    char comps[MAX_COMP][MAX_STR];
    int n_comps = 0;

    for (int i = 0; i < t.n_rows; ++i) {
        find_or_add_str(benches, &n_benches, MAX_KEYS, row_get(&t, &t.rows[i], c_bench));
        find_or_add_str(comps, &n_comps, MAX_COMP, row_get(&t, &t.rows[i], c_comp));
    }

    GeoAccum speed_geo[MAX_COMP];
    GeoAccum size_geo[MAX_COMP];
    memset(speed_geo, 0, sizeof(speed_geo));
    memset(size_geo, 0, sizeof(size_geo));

    printf("\n### Summary (Geomean Performance vs %s = 100.0%%, higher is faster)\n\n", baseline_col);
    printf("| Benchmark |");
    for (int ci = 0; ci < n_comps; ++ci) printf(" %s (ms) |", comps[ci]);
    printf("\n|---|");
    for (int ci = 0; ci < n_comps; ++ci) printf("---:|");
    printf("\n");

    for (int bi = 0; bi < n_benches; ++bi) {
        const Row *by_comp[MAX_COMP];
        memset(by_comp, 0, sizeof(by_comp));
        for (int i = 0; i < t.n_rows; ++i) {
            if (strcmp(row_get(&t, &t.rows[i], c_bench), benches[bi]) != 0) continue;
            const char *comp = row_get(&t, &t.rows[i], c_comp);
            for (int ci = 0; ci < n_comps; ++ci) {
                if (strcmp(comps[ci], comp) == 0) {
                    by_comp[ci] = &t.rows[i];
                    break;
                }
            }
        }

        double base_ms = 0.0;
        double base_sz = 0.0;
        for (int ci = 0; ci < n_comps; ++ci) {
            if (strcmp(comps[ci], baseline_col) == 0 && by_comp[ci] &&
                strcmp(row_get(&t, by_comp[ci], c_status), "OK") == 0) {
                base_ms = parse_double(row_get(&t, by_comp[ci], c_med));
                base_sz = parse_double(row_get(&t, by_comp[ci], c_sz));
                break;
            }
        }

        printf("| %s |", benches[bi]);
        for (int ci = 0; ci < n_comps; ++ci) {
            const Row *rec = by_comp[ci];
            if (!rec) {
                printf(" N/A |");
                continue;
            }
            const char *st = row_get(&t, rec, c_status);
            if (strcmp(st, "OK") != 0) {
                printf(" %s |", st[0] ? st : "N/A");
                continue;
            }
            double ms = parse_double(row_get(&t, rec, c_med));
            double sz = parse_double(row_get(&t, rec, c_sz));
            if (base_ms > 0.0 && ms > 0.0) {
                double ratio = base_ms / ms;
                geo_add(&speed_geo[ci], ratio);
                printf(" %.2f (%.1f%%) |", ms, ratio * 100.0);
            } else {
                printf(" %.2f |", ms);
            }
            if (base_sz > 0.0 && sz > 0.0) {
                geo_add(&size_geo[ci], sz / base_sz);
            }
        }
        printf("\n");
    }

    printf("| **Geomean Speed** |");
    for (int ci = 0; ci < n_comps; ++ci) {
        double gm = 0.0;
        if (geo_val(&speed_geo[ci], &gm)) {
            printf(" **%.1f%%** |", gm * 100.0);
        } else {
            printf(" N/A |");
        }
    }
    printf("\n");

    int has_sz = 0;
    for (int ci = 0; ci < n_comps; ++ci) {
        if (size_geo[ci].count > 0) has_sz = 1;
    }
    if (has_sz) {
        printf("| **Geomean Code Size** |");
        for (int ci = 0; ci < n_comps; ++ci) {
            double gm = 0.0;
            if (geo_val(&size_geo[ci], &gm)) {
                printf(" %.1f%% |", gm * 100.0);
            } else {
                printf(" N/A |");
            }
        }
        printf("\n");
    }

    table_free(&t);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Mode 2: embedded                                                          */
/* ------------------------------------------------------------------------- */
static int summarize_embedded(const char *tsv_path, const char *baseline_col) {
    Table t;
    if (table_load(&t, tsv_path) != 0) return 1;

    int c_tgt    = table_col_idx(&t, "target");
    int c_bench  = table_col_idx(&t, "benchmark");
    int c_comp   = table_col_idx(&t, "compiler");
    int c_cyc    = table_col_idx(&t, "cycles");
    int c_sz     = table_col_idx(&t, "code_bytes");
    int c_status = table_col_idx(&t, "status");

    char targets[MAX_COMP][MAX_STR];
    int n_targets = 0;
    for (int i = 0; i < t.n_rows; ++i) {
        find_or_add_str(targets, &n_targets, MAX_COMP, row_get(&t, &t.rows[i], c_tgt));
    }

    printf("\n### Embedded Summary (Geomean Speed vs %s = 100.0%%, higher is faster)\n\n", baseline_col);
    printf("| Target | Benchmarks | pirc vs clang (Cycles Speed) | pirc vs clang (Code Size) | pirc vs gcc (Cycles Speed) | pirc vs gcc (Code Size) |\n");
    printf("|---|---:|---:|---:|---:|---:|\n");

    for (int ti = 0; ti < n_targets; ++ti) {
        char benches[MAX_KEYS][MAX_STR];
        int n_benches = 0;
        for (int i = 0; i < t.n_rows; ++i) {
            if (strcmp(row_get(&t, &t.rows[i], c_tgt), targets[ti]) != 0) continue;
            find_or_add_str(benches, &n_benches, MAX_KEYS, row_get(&t, &t.rows[i], c_bench));
        }

        GeoAccum cyc_clang = {0.0, 0}, sz_clang = {0.0, 0};
        GeoAccum cyc_gcc = {0.0, 0}, sz_gcc = {0.0, 0};
        int n_ok = 0;

        for (int bi = 0; bi < n_benches; ++bi) {
            const Row *r_pirc = NULL, *r_clang = NULL, *r_gcc = NULL;
            for (int i = 0; i < t.n_rows; ++i) {
                if (strcmp(row_get(&t, &t.rows[i], c_tgt), targets[ti]) != 0) continue;
                if (strcmp(row_get(&t, &t.rows[i], c_bench), benches[bi]) != 0) continue;
                const char *c = row_get(&t, &t.rows[i], c_comp);
                if (strcmp(c, "pirc") == 0) r_pirc = &t.rows[i];
                else if (strcmp(c, "clang") == 0) r_clang = &t.rows[i];
                else if (strcmp(c, "gcc") == 0) r_gcc = &t.rows[i];
            }
            if (!r_pirc || strcmp(row_get(&t, r_pirc, c_status), "OK") != 0) continue;
            n_ok++;
            double p_cyc = parse_double(row_get(&t, r_pirc, c_cyc));
            double p_sz  = parse_double(row_get(&t, r_pirc, c_sz));
            if (r_clang && strcmp(row_get(&t, r_clang, c_status), "OK") == 0 && p_cyc > 0.0) {
                double c_val = parse_double(row_get(&t, r_clang, c_cyc));
                double s_val = parse_double(row_get(&t, r_clang, c_sz));
                geo_add(&cyc_clang, c_val / p_cyc);
                if (s_val > 0.0 && p_sz > 0.0) geo_add(&sz_clang, p_sz / s_val);
            }
            if (r_gcc && strcmp(row_get(&t, r_gcc, c_status), "OK") == 0 && p_cyc > 0.0) {
                double g_val = parse_double(row_get(&t, r_gcc, c_cyc));
                double s_val = parse_double(row_get(&t, r_gcc, c_sz));
                geo_add(&cyc_gcc, g_val / p_cyc);
                if (s_val > 0.0 && p_sz > 0.0) geo_add(&sz_gcc, p_sz / s_val);
            }
        }

        double v = 0.0;
        char s1[32], s2[32], s3[32], s4[32];
        if (geo_val(&cyc_clang, &v)) snprintf(s1, sizeof(s1), "%.1f%%", v * 100.0); else snprintf(s1, sizeof(s1), "N/A");
        if (geo_val(&sz_clang, &v))  snprintf(s2, sizeof(s2), "%.1f%%", v * 100.0); else snprintf(s2, sizeof(s2), "N/A");
        if (geo_val(&cyc_gcc, &v))   snprintf(s3, sizeof(s3), "%.1f%%", v * 100.0); else snprintf(s3, sizeof(s3), "N/A");
        if (geo_val(&sz_gcc, &v))    snprintf(s4, sizeof(s4), "%.1f%%", v * 100.0); else snprintf(s4, sizeof(s4), "N/A");
        printf("| `%s` | %d | **%s** | %s | **%s** | %s |\n",
               targets[ti], n_ok, s1, s2, s3, s4);
    }

    table_free(&t);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Mode 3: embedded-frontends                                                */
/* ------------------------------------------------------------------------- */
typedef struct {
    char target[MAX_STR];
    char frontend[MAX_STR];
} TgtFeKey;

static int find_or_add_tgt_fe(TgtFeKey *arr, int *n, int max_n,
                              const char *tgt, const char *fe) {
    for (int i = 0; i < *n; ++i) {
        if (strcmp(arr[i].target, tgt) == 0 && strcmp(arr[i].frontend, fe) == 0) {
            return i;
        }
    }
    if (*n >= max_n) return -1;
    snprintf(arr[*n].target, MAX_STR, "%s", tgt);
    snprintf(arr[*n].frontend, MAX_STR, "%s", fe);
    return (*n)++;
}

static int summarize_embedded_frontends(const char *tsv_path) {
    Table t;
    if (table_load(&t, tsv_path) != 0) return 1;
    if (t.n_rows == 0) {
        printf("(no rows)\n");
        table_free(&t);
        return 0;
    }

    int c_tgt    = table_col_idx(&t, "target");
    int c_fe     = table_col_idx(&t, "frontend");
    int c_bench  = table_col_idx(&t, "benchmark");
    int c_comp   = table_col_idx(&t, "compiler");
    int c_cyc    = table_col_idx(&t, "cycles");
    int c_status = table_col_idx(&t, "status");

    TgtFeKey groups[MAX_KEYS];
    int n_groups = 0;
    for (int i = 0; i < t.n_rows; ++i) {
        find_or_add_tgt_fe(groups, &n_groups, MAX_KEYS,
                           row_get(&t, &t.rows[i], c_tgt),
                           row_get(&t, &t.rows[i], c_fe));
    }

    printf("\n### Embedded Frontends Summary (Geomean Cycles Speed vs Reference = 100.0%%, higher is faster)\n\n");
    printf("| Target | Frontend | Kernels | Ref | pirc -O3 vs -O0 | pirc -O3 vs Ref |\n");
    printf("|---|---|---:|---|---:|---:|\n");

    GeoAccum all_o0_o3 = {0.0, 0};
    GeoAccum all_vs_ref = {0.0, 0};
    int total_ok = 0;

    for (int gi = 0; gi < n_groups; ++gi) {
        const char *tgt = groups[gi].target;
        const char *fe  = groups[gi].frontend;

        char benches[MAX_KEYS][MAX_STR];
        int n_benches = 0;
        for (int i = 0; i < t.n_rows; ++i) {
            if (strcmp(row_get(&t, &t.rows[i], c_tgt), tgt) != 0) continue;
            if (strcmp(row_get(&t, &t.rows[i], c_fe), fe) != 0) continue;
            find_or_add_str(benches, &n_benches, MAX_KEYS, row_get(&t, &t.rows[i], c_bench));
        }

        GeoAccum o0_o3 = {0.0, 0};
        GeoAccum vs_ref = {0.0, 0};
        char ref_name[MAX_STR] = "-";
        int n_ok = 0;

        for (int bi = 0; bi < n_benches; ++bi) {
            const Row *r_o0 = NULL, *r_o3 = NULL, *r_ref = NULL;
            for (int i = 0; i < t.n_rows; ++i) {
                if (strcmp(row_get(&t, &t.rows[i], c_tgt), tgt) != 0) continue;
                if (strcmp(row_get(&t, &t.rows[i], c_fe), fe) != 0) continue;
                if (strcmp(row_get(&t, &t.rows[i], c_bench), benches[bi]) != 0) continue;
                const char *c = row_get(&t, &t.rows[i], c_comp);
                if (strcmp(c, "pirc_O0") == 0) r_o0 = &t.rows[i];
                else if (strcmp(c, "pirc_O3") == 0) r_o3 = &t.rows[i];
                else r_ref = &t.rows[i];
            }
            if (!r_o3 || strcmp(row_get(&t, r_o3, c_status), "OK") != 0) continue;
            n_ok++;
            total_ok++;
            double c3 = parse_double(row_get(&t, r_o3, c_cyc));
            if (r_o0 && strcmp(row_get(&t, r_o0, c_status), "OK") == 0 && c3 > 0.0) {
                double c0 = parse_double(row_get(&t, r_o0, c_cyc));
                geo_add(&o0_o3, c0 / c3);
                geo_add(&all_o0_o3, c0 / c3);
            }
            if (r_ref) {
                snprintf(ref_name, sizeof(ref_name), "%s", row_get(&t, r_ref, c_comp));
                if (strcmp(row_get(&t, r_ref, c_status), "OK") == 0 && c3 > 0.0) {
                    double cr = parse_double(row_get(&t, r_ref, c_cyc));
                    geo_add(&vs_ref, cr / c3);
                    geo_add(&all_vs_ref, cr / c3);
                }
            }
        }

        double v = 0.0;
        char s_o0[32], s_ref[32];
        if (geo_val(&o0_o3, &v))  snprintf(s_o0, sizeof(s_o0), "%.2fx", v); else snprintf(s_o0, sizeof(s_o0), "N/A");
        if (geo_val(&vs_ref, &v)) snprintf(s_ref, sizeof(s_ref), "**%.1f%%**", v * 100.0); else snprintf(s_ref, sizeof(s_ref), "N/A");
        printf("| `%s` | %s | %d | %s | %s | %s |\n",
               tgt, fe, n_ok, ref_name, s_o0, s_ref);
    }

    if (n_groups > 1) {
        double v = 0.0;
        char s_o0[32], s_ref[32];
        if (geo_val(&all_o0_o3, &v))  snprintf(s_o0, sizeof(s_o0), "**%.2fx**", v); else snprintf(s_o0, sizeof(s_o0), "N/A");
        if (geo_val(&all_vs_ref, &v)) snprintf(s_ref, sizeof(s_ref), "**%.1f%%**", v * 100.0); else snprintf(s_ref, sizeof(s_ref), "N/A");
        printf("| **Geomean (All)** | **all** | %d | ref | %s | %s |\n",
               total_ok, s_o0, s_ref);
    }

    table_free(&t);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Mode 4: elf32-code-bytes                                                  */
/* ------------------------------------------------------------------------- */
static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64_le(const uint8_t *p) {
    return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4) << 32);
}

static int cmd_elf32_code_bytes(const char *obj_path) {
    FILE *f = fopen(obj_path, "rb");
    if (!f) {
        printf("0\n");
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        printf("0\n");
        return 0;
    }
    long fsz = ftell(f);
    if (fsz < 52) {
        fclose(f);
        printf("0\n");
        return 0;
    }
    rewind(f);
    size_t len = (size_t)fsz;
    uint8_t *buf = (uint8_t *)malloc(len);
    if (!buf) {
        fclose(f);
        printf("0\n");
        return 0;
    }
    size_t nread = fread(buf, 1, len, f);
    fclose(f);
    if (nread != len || buf[0] != 0x7fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F' ||
        (buf[4] != 1u && buf[4] != 2u)) {
        free(buf);
        printf("0\n");
        return 0;
    }
    uint64_t total = 0;
    if (buf[4] == 1u) {
        uint32_t e_shoff     = rd_u32_le(buf + 32);
        uint16_t e_shentsize = rd_u16_le(buf + 46);
        uint16_t e_shnum     = rd_u16_le(buf + 48);
        for (uint16_t i = 0; i < e_shnum; ++i) {
            uint64_t off = (uint64_t)e_shoff + (uint64_t)i * (uint64_t)e_shentsize;
            if (off + 24u > (uint64_t)len) break;
            uint32_t sh_type  = rd_u32_le(buf + off + 4);
            uint32_t sh_flags = rd_u32_le(buf + off + 8);
            uint32_t sh_size  = rd_u32_le(buf + off + 20);
            /* SHF_ALLOC (0x2) & not SHT_NOBITS (8) & (SHF_EXECINSTR 0x4 or not SHF_WRITE 0x1) */
            if ((sh_flags & 0x2u) && sh_type != 8u && ((sh_flags & 0x4u) || !(sh_flags & 0x1u))) {
                total += sh_size;
            }
        }
    } else if (len >= 64u) {
        uint64_t e_shoff     = rd_u64_le(buf + 40);
        uint16_t e_shentsize = rd_u16_le(buf + 58);
        uint16_t e_shnum     = rd_u16_le(buf + 60);
        for (uint16_t i = 0; i < e_shnum; ++i) {
            uint64_t off = e_shoff + (uint64_t)i * (uint64_t)e_shentsize;
            if (off + 40u > (uint64_t)len) break;
            uint32_t sh_type  = rd_u32_le(buf + off + 4);
            uint64_t sh_flags = rd_u64_le(buf + off + 8);
            uint64_t sh_size  = rd_u64_le(buf + off + 32);
            /* SHF_ALLOC (0x2) & not SHT_NOBITS (8) & (SHF_EXECINSTR 0x4 or not SHF_WRITE 0x1) */
            if ((sh_flags & 0x2u) && sh_type != 8u && ((sh_flags & 0x4u) || !(sh_flags & 0x1u))) {
                total += sh_size;
            }
        }
    }
    free(buf);
    printf("%" PRIu64 "\n", total);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Mode 5: time-binary                                                       */
/* ------------------------------------------------------------------------- */
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int run_child_capture(const char *bin_path, char *out_buf, size_t out_cap) {
    int pipefd[2] = {-1, -1};
    if (out_buf && out_cap > 0) {
        if (pipe(pipefd) != 0) return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return -1;
    }
    if (pid == 0) {
        if (pipefd[1] >= 0) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[1]);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                close(dn);
            }
        }
        int dn_err = open("/dev/null", O_WRONLY);
        if (dn_err >= 0) {
            dup2(dn_err, STDERR_FILENO);
            close(dn_err);
        }
        char *argv_c[2];
        argv_c[0] = (char *)(uintptr_t)bin_path;
        argv_c[1] = NULL;
        execv(bin_path, argv_c);
        _exit(127);
    }
    if (pipefd[0] >= 0) {
        close(pipefd[1]);
        size_t pos = 0;
        while (pos + 1 < out_cap) {
            ssize_t r = read(pipefd[0], out_buf + pos, out_cap - 1 - pos);
            if (r <= 0) break;
            pos += (size_t)r;
        }
        /* Drain any remaining bytes so child never SIGPIPEs */
        char junk[256];
        while (read(pipefd[0], junk, sizeof(junk)) > 0) {}
        out_buf[pos] = '\0';
        close(pipefd[0]);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return 0;
}

static void sort_u64(uint64_t *a, int n) {
    for (int i = 1; i < n; ++i) {
        uint64_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

static int cmd_time_binary(const char *bin_path, int samples) {
    if (samples < 1) samples = 1;
    if (samples > 64) samples = 64;

    char out[4096];
    out[0] = '\0';
    if (run_child_capture(bin_path, out, sizeof(out)) != 0) {
        fprintf(stderr, "stats_report: execution failed for '%s'\n", bin_path);
        return 1;
    }

    char chk[MAX_STR] = "";
    const char *p = out;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        size_t tlen = (size_t)(p - tok);
        if (tlen > 4 && strncmp(tok, "CHK=", 4) == 0) {
            size_t clen = tlen - 4;
            if (clen >= sizeof(chk)) clen = sizeof(chk) - 1;
            memcpy(chk, tok + 4, clen);
            chk[clen] = '\0';
            break;
        }
    }

    uint64_t times[64];
    for (int s = 0; s < samples; ++s) {
        uint64_t t0 = now_ns();
        if (run_child_capture(bin_path, NULL, 0) != 0) {
            fprintf(stderr, "stats_report: timed run failed for '%s'\n", bin_path);
            return 1;
        }
        uint64_t t1 = now_ns();
        times[s] = t1 - t0;
    }
    sort_u64(times, samples);
    double med_ms = (double)times[samples / 2] / 1e6;
    double min_ms = (double)times[0] / 1e6;
    printf("%.3f %.3f %s\n", med_ms, min_ms, chk);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
                "Usage: stats_report <mainframe|embedded|embedded-frontends|elf32-code-bytes|time-binary> <arg> [opt]\n");
        return 2;
    }
    const char *mode = argv[1];
    const char *arg1 = argv[2];
    if (strcmp(mode, "mainframe") == 0) {
        const char *base = (argc > 3) ? argv[3] : "clang";
        return summarize_mainframe(arg1, base);
    } else if (strcmp(mode, "embedded") == 0) {
        const char *base = (argc > 3) ? argv[3] : "clang";
        return summarize_embedded(arg1, base);
    } else if (strcmp(mode, "embedded-frontends") == 0) {
        return summarize_embedded_frontends(arg1);
    } else if (strcmp(mode, "elf32-code-bytes") == 0) {
        return cmd_elf32_code_bytes(arg1);
    } else if (strcmp(mode, "time-binary") == 0) {
        int samples = (argc > 3) ? atoi(argv[3]) : 5;
        return cmd_time_binary(arg1, samples);
    }
    fprintf(stderr, "Unknown mode: %s\n", mode);
    return 2;
}
