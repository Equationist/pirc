/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "boot/boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Open-Addressed Packrat Memo Table
 * ========================================================================= */

typedef struct {
    bool     used;
    int32_t  rule_idx;
    int32_t  min_prec;
    uint32_t pos;
    bool     ok;
    uint32_t end_pos;
    BootVal  val;
} MemoSlot;

typedef struct {
    MemoSlot *slots;
    uint32_t  cap;
    uint32_t  len;
} MemoTable;

static void memo_init(MemoTable *m) {
    m->cap   = 1024u;
    m->len   = 0u;
    m->slots = (MemoSlot *)calloc((size_t)m->cap, sizeof(MemoSlot));
    if (!m->slots) abort();
}

static void memo_destroy(MemoTable *m) {
    free(m->slots);
    m->slots = NULL;
    m->cap   = 0u;
    m->len   = 0u;
}

static uint32_t memo_hash(int32_t rule_idx, int32_t min_prec, uint32_t pos) {
    uint64_t k = ((uint64_t)(uint32_t)(rule_idx + 1) << 32) | (uint64_t)pos;
    k ^= (uint64_t)(uint32_t)min_prec * 0x9e3779b97f4a7c15ULL;
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return (uint32_t)k;
}

static void memo_grow(MemoTable *m) {
    uint32_t ncap = m->cap * 2u;
    MemoSlot *ns  = (MemoSlot *)calloc((size_t)ncap, sizeof(MemoSlot));
    if (!ns) abort();
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0u; i < m->cap; ++i) {
        if (!m->slots[i].used) continue;
        uint32_t idx = memo_hash(m->slots[i].rule_idx, m->slots[i].min_prec, m->slots[i].pos) & mask;
        while (ns[idx].used) idx = (idx + 1u) & mask;
        ns[idx] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap   = ncap;
}

static bool memo_get(const MemoTable *m, int32_t rule_idx, int32_t min_prec, uint32_t pos,
                     bool *out_ok, uint32_t *out_end, BootVal *out_val) {
    uint32_t mask = m->cap - 1u;
    uint32_t idx  = memo_hash(rule_idx, min_prec, pos) & mask;
    while (m->slots[idx].used) {
        if (m->slots[idx].rule_idx == rule_idx &&
            m->slots[idx].min_prec == min_prec &&
            m->slots[idx].pos == pos) {
            *out_ok  = m->slots[idx].ok;
            *out_end = m->slots[idx].end_pos;
            *out_val = m->slots[idx].val;
            return true;
        }
        idx = (idx + 1u) & mask;
    }
    return false;
}

static void memo_put(MemoTable *m, int32_t rule_idx, int32_t min_prec, uint32_t pos,
                     bool ok, uint32_t end_pos, BootVal val) {
    if (m->len >= m->cap / 2u) memo_grow(m);
    uint32_t mask = m->cap - 1u;
    uint32_t idx  = memo_hash(rule_idx, min_prec, pos) & mask;
    while (m->slots[idx].used &&
           !(m->slots[idx].rule_idx == rule_idx &&
             m->slots[idx].min_prec == min_prec &&
             m->slots[idx].pos == pos)) {
        idx = (idx + 1u) & mask;
    }
    if (!m->slots[idx].used) m->len++;
    m->slots[idx].used     = true;
    m->slots[idx].rule_idx = rule_idx;
    m->slots[idx].min_prec = min_prec;
    m->slots[idx].pos      = pos;
    m->slots[idx].ok       = ok;
    m->slots[idx].end_pos  = end_pos;
    m->slots[idx].val      = val;
}

/* =========================================================================
 * PEG + Pratt Parser
 * ========================================================================= */

typedef struct {
    BootEvalCtx          *ctx;
    const SrcTokenStream *ts;
    MemoTable             memo;
    uint32_t              furthest_pos;
    const char           *furthest_expect;
    bool                  fatal;
    char                 *err;
    size_t                err_cap;
} PegParser;

static void record_fail(PegParser *p, uint32_t pos, const char *expect) {
    if (pos >= p->furthest_pos) {
        p->furthest_pos    = pos;
        p->furthest_expect = expect;
    }
}

static bool is_alpha_lit(const char *s) {
    if (!s || !s[0]) return false;
    unsigned char c = (unsigned char)s[0];
    return isalpha(c) || c == '_';
}

static bool lit_matches(const PegParser *p, const SrcToken *tok, const char *lit) {
    if (tok->kind == STOK_EOF) return false;
    bool ci = p->ctx->spec->lex.case_insensitive && is_alpha_lit(lit);
    if (!ci) return strcmp(tok->text, lit) == 0;
    const char *a = tok->text;
    const char *b = lit;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool peg_eval(PegParser *p, const PegExpr *e, uint32_t *pos,
                     BootMap *binds, BootVal *out);
static bool peg_eval_pratt(PegParser *p, const PegExpr *pe, int32_t min_prec,
                           bool gate_prefix, uint32_t *pos, BootVal *out);

/* Unwrap a single-item PEG_SEQ without action to find an underlying PEG_PRATT */
static const PegExpr *unwrap_pratt(const PegExpr *e) {
    while (e && e->kind == PEG_SEQ && e->sub_count == 1u && e->action == NULL) {
        e = e->subs[0];
    }
    return (e && e->kind == PEG_PRATT) ? e : NULL;
}

static bool peg_eval_rule(PegParser *p, int32_t rule_idx, int32_t min_prec,
                          uint32_t *pos, BootVal *out) {
    uint32_t start_pos = *pos;
    bool     cached_ok = false;
    uint32_t cached_end = 0u;
    BootVal  cached_val = boot_val_nil();
    if (memo_get(&p->memo, rule_idx, min_prec, start_pos, &cached_ok, &cached_end, &cached_val)) {
        if (cached_ok) {
            *pos = cached_end;
            *out = cached_val;
        }
        return cached_ok;
    }

    const BootGramRule *rule = &p->ctx->spec->grammar.data[rule_idx];
    uint32_t cur = start_pos;
    BootVal  res = boot_val_nil();
    const PegExpr *pratt = (min_prec > 0) ? unwrap_pratt(rule->body) : NULL;
    bool ok = pratt ? peg_eval_pratt(p, pratt, min_prec, true, &cur, &res)
                    : peg_eval(p, rule->body, &cur, NULL, &res);
    if (p->fatal) return false;
    memo_put(&p->memo, rule_idx, min_prec, start_pos, ok, cur, res);
    if (ok) {
        *pos = cur;
        *out = res;
    }
    return ok;
}

static bool peg_eval_pratt(PegParser *p, const PegExpr *pe, int32_t min_prec,
                           bool gate_prefix, uint32_t *pos, BootVal *out) {
    uint32_t start_pos = *pos;
    BootVal  lhs       = boot_val_nil();
    bool     got_lhs   = false;

    /* 1. Try prefix clauses in declaration order */
    for (uint32_t i = 0u; i < pe->pratt_count; ++i) {
        const PrattClause *cl = &pe->pratt_clauses[i];
        if (gate_prefix && cl->prec < min_prec) continue;
        if (cl->kind == PRATT_PREFIX_OP) {
            const SrcToken *tok = &p->ts->tokens[*pos];
            const char *matched_op = NULL;
            for (uint32_t k = 0u; k < cl->op_count; ++k) {
                if (lit_matches(p, tok, cl->ops[k])) {
                    matched_op = tok->text;
                    break;
                }
            }
            if (!matched_op) continue;
            uint32_t saved = *pos;
            (*pos)++;
            BootVal rhs = boot_val_nil();
            if (!peg_eval_pratt(p, pe, cl->prec, false, pos, &rhs)) {
                *pos = saved;
                if (p->fatal) return false;
                continue;
            }
            BootMap *b = boot_map_new(p->ctx);
            boot_map_set(b, "$op", boot_val_str(matched_op));
            boot_map_set(b, "$rhs", rhs);
            if (!boot_eval_action(p->ctx, cl->action, b,
                                  tok->file_id, tok->line, tok->col,
                                  &lhs, p->err, p->err_cap)) {
                p->fatal = true;
                return false;
            }
            got_lhs = true;
            break;
        } else if (cl->kind == PRATT_PREFIX_PEG) {
            uint32_t saved = *pos;
            const SrcToken *tok = &p->ts->tokens[saved];
            BootMap *b = boot_map_new(p->ctx);
            BootVal tmp = boot_val_nil();
            if (!peg_eval(p, cl->peg, pos, b, &tmp)) {
                *pos = saved;
                if (p->fatal) return false;
                continue;
            }
            BootVal rhs = boot_val_nil();
            if (!peg_eval_pratt(p, pe, cl->prec, false, pos, &rhs)) {
                *pos = saved;
                if (p->fatal) return false;
                continue;
            }
            boot_map_set(b, "$rhs", rhs);
            if (!boot_eval_action(p->ctx, cl->action, b,
                                  tok->file_id, tok->line, tok->col,
                                  &lhs, p->err, p->err_cap)) {
                p->fatal = true;
                return false;
            }
            got_lhs = true;
            break;
        }
    }

    /* 2. Otherwise parse atom */
    if (!got_lhs) {
        if (!peg_eval(p, pe->pratt_atom, pos, NULL, &lhs)) {
            *pos = start_pos;
            return false;
        }
    }

    /* 3. Loop postfix / infix clauses while any clause with prec >= min_prec matches.
     *    Try higher precedence first so postfix/tighter ops beat looser ops cleanly. */
    for (;;) {
        bool progressed = false;
        int32_t best_try_prec = INT32_MAX;

        /* Iterate precedence tiers from highest down to min_prec */
        for (;;) {
            int32_t tier = INT32_MIN;
            for (uint32_t i = 0u; i < pe->pratt_count; ++i) {
                const PrattClause *cl = &pe->pratt_clauses[i];
                if (cl->kind == PRATT_PREFIX_OP || cl->kind == PRATT_PREFIX_PEG) continue;
                if (cl->prec >= min_prec && cl->prec < best_try_prec && cl->prec > tier) {
                    tier = cl->prec;
                }
            }
            if (tier == INT32_MIN) break;
            best_try_prec = tier;

            for (uint32_t i = 0u; i < pe->pratt_count; ++i) {
                const PrattClause *cl = &pe->pratt_clauses[i];
                if (cl->kind == PRATT_PREFIX_OP || cl->kind == PRATT_PREFIX_PEG) continue;
                if (cl->prec != tier) continue;

                uint32_t saved = *pos;
                const SrcToken *tok = &p->ts->tokens[saved];

                if (cl->kind == PRATT_POSTFIX) {
                    BootMap *b = boot_map_new(p->ctx);
                    boot_map_set(b, "$lhs", lhs);
                    BootVal tmp = boot_val_nil();
                    if (!peg_eval(p, cl->peg, pos, b, &tmp)) {
                        *pos = saved;
                        if (p->fatal) return false;
                        continue;
                    }
                    BootVal next_lhs = boot_val_nil();
                    if (!boot_eval_action(p->ctx, cl->action, b,
                                          tok->file_id, tok->line, tok->col,
                                          &next_lhs, p->err, p->err_cap)) {
                        p->fatal = true;
                        return false;
                    }
                    lhs        = next_lhs;
                    progressed = true;
                    break;
                } else if (cl->kind == PRATT_LEFT || cl->kind == PRATT_RIGHT) {
                    const char *matched_op = NULL;
                    for (uint32_t k = 0u; k < cl->op_count; ++k) {
                        if (lit_matches(p, tok, cl->ops[k])) {
                            matched_op = tok->text;
                            break;
                        }
                    }
                    if (!matched_op) continue;
                    (*pos)++;
                    int32_t next_min = (cl->kind == PRATT_LEFT) ? (cl->prec + 1) : cl->prec;
                    BootVal rhs = boot_val_nil();
                    if (!peg_eval_pratt(p, pe, next_min, false, pos, &rhs)) {
                        *pos = saved;
                        if (p->fatal) return false;
                        continue;
                    }
                    BootMap *b = boot_map_new(p->ctx);
                    boot_map_set(b, "$op", boot_val_str(matched_op));
                    boot_map_set(b, "$lhs", lhs);
                    boot_map_set(b, "$rhs", rhs);
                    BootVal next_lhs = boot_val_nil();
                    if (!boot_eval_action(p->ctx, cl->action, b,
                                          tok->file_id, tok->line, tok->col,
                                          &next_lhs, p->err, p->err_cap)) {
                        p->fatal = true;
                        return false;
                    }
                    lhs        = next_lhs;
                    progressed = true;
                    break;
                } else if (cl->kind == PRATT_INFIX_LEFT || cl->kind == PRATT_INFIX_RIGHT) {
                    BootMap *b = boot_map_new(p->ctx);
                    boot_map_set(b, "$lhs", lhs);
                    BootVal tmp = boot_val_nil();
                    if (!peg_eval(p, cl->peg, pos, b, &tmp)) {
                        *pos = saved;
                        if (p->fatal) return false;
                        continue;
                    }
                    int32_t next_min = (cl->kind == PRATT_INFIX_LEFT) ? (cl->prec + 1) : cl->prec;
                    BootVal rhs = boot_val_nil();
                    if (!peg_eval_pratt(p, pe, next_min, false, pos, &rhs)) {
                        *pos = saved;
                        if (p->fatal) return false;
                        continue;
                    }
                    boot_map_set(b, "$rhs", rhs);
                    BootVal next_lhs = boot_val_nil();
                    if (!boot_eval_action(p->ctx, cl->action, b,
                                          tok->file_id, tok->line, tok->col,
                                          &next_lhs, p->err, p->err_cap)) {
                        p->fatal = true;
                        return false;
                    }
                    lhs        = next_lhs;
                    progressed = true;
                    break;
                }
            }
            if (progressed) break;
        }
        if (!progressed) break;
    }

    *out = lhs;
    return true;
}

static bool peg_eval(PegParser *p, const PegExpr *e, uint32_t *pos,
                     BootMap *binds, BootVal *out) {
    if (p->fatal) return false;
    switch (e->kind) {
    case PEG_LIT: {
        const SrcToken *tok = &p->ts->tokens[*pos];
        if (lit_matches(p, tok, e->text)) {
            (*pos)++;
            *out = boot_val_str(tok->text);
            return true;
        }
        record_fail(p, *pos, e->text);
        return false;
    }
    case PEG_TOKEN: {
        const SrcToken *tok = &p->ts->tokens[*pos];
        if (tok->kind == e->tok_kind) {
            (*pos)++;
            *out = boot_val_str(tok->text);
            return true;
        }
        record_fail(p, *pos, e->text);
        return false;
    }
    case PEG_RULE: {
        if (e->rule_idx < 0) {
            snprintf(p->err, p->err_cap, "undefined grammar rule '%s'", e->text);
            p->fatal = true;
            return false;
        }
        return peg_eval_rule(p, e->rule_idx, e->min_prec, pos, out);
    }
    case PEG_BIND: {
        BootVal v = boot_val_nil();
        if (!peg_eval(p, e->subs[0], pos, binds, &v)) return false;
        if (binds && e->text) {
            boot_map_set(binds, e->text, v);
        }
        *out = v;
        return true;
    }
    case PEG_SEQ: {
        uint32_t saved = *pos;
        const SrcToken *start_tok = &p->ts->tokens[saved];
        BootMap *local_binds = (e->action != NULL || binds == NULL)
                                   ? boot_map_new(p->ctx)
                                   : binds;
        BootVal  last_val     = boot_val_nil();
        BootVal  single_bind  = boot_val_nil();
        uint32_t bind_count   = 0u;
        BootList *items       = NULL;
        if (e->action == NULL && e->sub_count > 1u) {
            items = boot_list_new(p->ctx);
        }

        for (uint32_t i = 0u; i < e->sub_count; ++i) {
            BootVal v = boot_val_nil();
            if (!peg_eval(p, e->subs[i], pos, local_binds, &v)) {
                *pos = saved;
                return false;
            }
            last_val = v;
            if (e->subs[i]->kind == PEG_BIND) {
                single_bind = v;
                bind_count++;
            }
            if (items) boot_list_push(items, v);
        }

        if (e->action != NULL) {
            if (!boot_eval_action(p->ctx, e->action, local_binds,
                                  start_tok->file_id, start_tok->line, start_tok->col,
                                  out, p->err, p->err_cap)) {
                p->fatal = true;
                return false;
            }
        } else if (e->sub_count == 1u) {
            *out = last_val;
        } else if (bind_count == 1u) {
            *out = single_bind;
        } else {
            BootVal lv;
            lv.kind   = BVAL_LIST;
            lv.u.list = items;
            *out      = lv;
        }
        return true;
    }
    case PEG_CHOICE: {
        uint32_t saved = *pos;
        for (uint32_t i = 0u; i < e->sub_count; ++i) {
            *pos = saved;
            BootVal v = boot_val_nil();
            if (peg_eval(p, e->subs[i], pos, binds, &v)) {
                *out = v;
                return true;
            }
            if (p->fatal) return false;
        }
        *pos = saved;
        return false;
    }
    case PEG_OPT: {
        uint32_t saved = *pos;
        BootVal v = boot_val_nil();
        if (peg_eval(p, e->subs[0], pos, binds, &v)) {
            *out = v;
        } else {
            if (p->fatal) return false;
            *pos = saved;
            *out = boot_val_nil();
        }
        return true;
    }
    case PEG_STAR:
    case PEG_PLUS: {
        uint32_t saved = *pos;
        BootList *list = boot_list_new(p->ctx);
        for (;;) {
            uint32_t before = *pos;
            BootVal v = boot_val_nil();
            if (!peg_eval(p, e->subs[0], pos, NULL, &v)) {
                if (p->fatal) return false;
                *pos = before;
                break;
            }
            boot_list_push(list, v);
            if (*pos == before) break; /* guard against zero-width infinite loop */
        }
        if (e->kind == PEG_PLUS && list->len == 0u) {
            *pos = saved;
            return false;
        }
        BootVal lv;
        lv.kind   = BVAL_LIST;
        lv.u.list = list;
        *out      = lv;
        return true;
    }
    case PEG_AND: {
        uint32_t saved = *pos;
        BootVal tmp = boot_val_nil();
        bool ok = peg_eval(p, e->subs[0], pos, NULL, &tmp);
        *pos = saved;
        *out = boot_val_nil();
        return ok;
    }
    case PEG_NOT: {
        uint32_t saved = *pos;
        BootVal tmp = boot_val_nil();
        bool ok = peg_eval(p, e->subs[0], pos, NULL, &tmp);
        *pos = saved;
        if (p->fatal) return false;
        *out = boot_val_nil();
        return !ok;
    }
    case PEG_SEP_BY: {
        uint32_t saved = *pos;
        BootList *list = boot_list_new(p->ctx);
        BootVal first  = boot_val_nil();
        uint32_t p0    = *pos;
        if (peg_eval(p, e->subs[0], pos, NULL, &first)) {
            boot_list_push(list, first);
            for (;;) {
                uint32_t before_sep = *pos;
                BootVal sep_v = boot_val_nil();
                if (!peg_eval(p, e->subs[1], pos, NULL, &sep_v)) {
                    if (p->fatal) return false;
                    *pos = before_sep;
                    break;
                }
                uint32_t after_sep = *pos;
                BootVal item = boot_val_nil();
                if (!peg_eval(p, e->subs[0], pos, NULL, &item)) {
                    if (p->fatal) return false;
                    if (e->allow_trailing) {
                        *pos = after_sep;
                    } else {
                        *pos = before_sep;
                    }
                    break;
                }
                boot_list_push(list, item);
                if (*pos == before_sep) break;
            }
        } else {
            if (p->fatal) return false;
            *pos = p0;
            if (!e->allow_empty) {
                *pos = saved;
                return false;
            }
        }
        BootVal lv;
        lv.kind   = BVAL_LIST;
        lv.u.list = list;
        *out      = lv;
        return true;
    }
    case PEG_PRATT: {
        return peg_eval_pratt(p, e, 0, false, pos, out);
    }
    }
    return false;
}

bool boot_parse_tokens(BootEvalCtx *ctx, const SrcTokenStream *ts,
                       const char *start_rule, BootVal *out_ast,
                       char *err, size_t err_cap) {
    int32_t start_idx = -1;
    if (start_rule) {
        for (uint32_t i = 0u; i < ctx->spec->grammar.len; ++i) {
            if (strcmp(ctx->spec->grammar.data[i].name, start_rule) == 0) {
                start_idx = (int32_t)i;
                break;
            }
        }
    } else if (ctx->spec->grammar.len > 0u) {
        start_idx = 0;
    }
    if (start_idx < 0) {
        snprintf(err, err_cap, "grammar start rule '%s' not found",
                 start_rule ? start_rule : "<first>");
        return false;
    }

    PegParser p;
    memset(&p, 0, sizeof(p));
    p.ctx     = ctx;
    p.ts      = ts;
    p.err     = err;
    p.err_cap = err_cap;
    memo_init(&p.memo);

    uint32_t pos = 0u;
    BootVal  ast = boot_val_nil();
    bool ok = peg_eval_rule(&p, start_idx, 0, &pos, &ast);

    if (p.fatal) {
        memo_destroy(&p.memo);
        return false;
    }
    if (!ok || ts->tokens[pos].kind != STOK_EOF) {
        uint32_t fpos = (p.furthest_pos > pos) ? p.furthest_pos : pos;
        if (fpos >= ts->len) fpos = ts->len - 1u;
        const SrcToken *ft = &ts->tokens[fpos];
        snprintf(err, err_cap, "%s:%u:%u: parse error near '%s'%s%s",
                 ts->filename ? ts->filename : "<input>",
                 ft->line, ft->col,
                 (ft->kind == STOK_EOF) ? "<EOF>" : ft->text,
                 p.furthest_expect ? " (expected " : "",
                 p.furthest_expect ? p.furthest_expect : "");
        if (p.furthest_expect) {
            size_t cur_l = strlen(err);
            if (cur_l + 2u < err_cap) {
                err[cur_l]     = ')';
                err[cur_l + 1] = '\0';
            }
        }
        memo_destroy(&p.memo);
        return false;
    }

    memo_destroy(&p.memo);
    *out_ast = ast;
    return true;
}
