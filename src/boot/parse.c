/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Packrat-memoized PEG + Pratt precedence-climbing parser engine.
 */

#include "boot/boot.h"

#include <stdlib.h>
#include <string.h>

typedef struct MemoSlot {
    uint64_t key;
    uint32_t epoch;
    uint8_t state;      /* 0 = empty, 1 = ok, 2 = fail */
    uint32_t end_pos;
    Node *node;
} MemoSlot;

typedef struct PegParser {
    PmlSpec *spec;
    const TokenStream *ts;
    const char *filename;
    FILE *err;
    MemoSlot *memo;
    uint32_t memo_cap;
    uint32_t memo_count;
    uint32_t farthest_pos;
    const char *farthest_exp;
    TypeNameSet *known_types;
    uint32_t type_epoch;
} PegParser;

static const char *type_name_canon(const PegParser *p, const char *name) {
    if (!name) return "";
    if (p->spec->policy.case_sensitive) return intern_s(&p->spec->intern, name);
    return intern_lower_n(&p->spec->intern, name, strlen(name));
}

static bool known_types_has(const PegParser *p, const char *canon) {
    if (!p->known_types || !canon) return false;
    for (uint32_t i = 0; i < p->known_types->count; i++) {
        if (p->known_types->names[i] == canon || strcmp(p->known_types->names[i], canon) == 0) {
            return true;
        }
    }
    return false;
}

static void known_types_add(PegParser *p, const char *name) {
    if (!p->known_types || !name || !name[0]) return;
    const char *canon = type_name_canon(p, name);
    if (known_types_has(p, canon)) return;
    if (p->known_types->count >= p->known_types->cap) {
        p->known_types->cap = p->known_types->cap ? p->known_types->cap * 2 : 64;
        p->known_types->names = (const char **)realloc(
            p->known_types->names, sizeof(const char *) * p->known_types->cap);
        if (!p->known_types->names) abort();
    }
    p->known_types->names[p->known_types->count++] = canon;
    p->type_epoch++;
}

static void known_types_rollback(PegParser *p, uint32_t saved_count) {
    if (p->known_types && p->known_types->count != saved_count) {
        p->known_types->count = saved_count;
        p->type_epoch++;
    }
}

static void register_types_from_node(PegParser *p, const Node *n) {
    if (!n || !p->known_types) return;
    if (n->kind == NODE_LIST) {
        for (uint32_t i = 0; i < n->nkids; i++) {
            register_types_from_node(p, n->kids[i]);
        }
        return;
    }
    if (n->kind == NODE_TYPE_ALIAS && n->nkids >= 1 && n->kids[0] && n->kids[0]->tag) {
        known_types_add(p, n->kids[0]->tag);
        return;
    }
    if (p->spec->policy.struct_tags_are_types &&
        (n->kind == NODE_TYPE_STRUCT || n->kind == NODE_TYPE_UNION || n->kind == NODE_TYPE_ENUM) &&
        n->nkids >= 1 && n->kids[0] && n->kids[0]->tag) {
        known_types_add(p, n->kids[0]->tag);
    }
}

static uint64_t memo_hash(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static void memo_init(PegParser *p, uint32_t cap) {
    uint32_t c = 1024;
    while (c < cap) c <<= 1;
    p->memo_cap = c;
    p->memo_count = 0;
    p->memo = (MemoSlot *)calloc(c, sizeof(MemoSlot));
    if (!p->memo) abort();
}

static void memo_grow(PegParser *p) {
    uint32_t ncap = p->memo_cap * 2;
    MemoSlot *nm = (MemoSlot *)calloc(ncap, sizeof(MemoSlot));
    if (!nm) abort();
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < p->memo_cap; i++) {
        if (p->memo[i].state != 0) {
            uint32_t idx = (uint32_t)(memo_hash(p->memo[i].key) & mask);
            while (nm[idx].state != 0) idx = (idx + 1) & mask;
            nm[idx] = p->memo[i];
        }
    }
    free(p->memo);
    p->memo = nm;
    p->memo_cap = ncap;
}

static MemoSlot *memo_lookup(const PegParser *p, uint64_t key) {
    uint32_t mask = p->memo_cap - 1;
    uint32_t idx = (uint32_t)(memo_hash(key) & mask);
    while (p->memo[idx].state != 0) {
        if (p->memo[idx].key == key) {
            return (p->memo[idx].epoch == p->type_epoch) ? &p->memo[idx] : NULL;
        }
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static void memo_store(PegParser *p, uint64_t key, bool ok, uint32_t end_pos, Node *node) {
    if ((p->memo_count + 1) * 10 >= p->memo_cap * 7) memo_grow(p);
    uint32_t mask = p->memo_cap - 1;
    uint32_t idx = (uint32_t)(memo_hash(key) & mask);
    while (p->memo[idx].state != 0 && p->memo[idx].key != key) {
        idx = (idx + 1) & mask;
    }
    if (p->memo[idx].state == 0) p->memo_count++;
    p->memo[idx].key = key;
    p->memo[idx].epoch = p->type_epoch;
    p->memo[idx].state = ok ? 1 : 2;
    p->memo[idx].end_pos = end_pos;
    p->memo[idx].node = node;
}

static void note_fail(PegParser *p, uint32_t pos, const char *exp) {
    if (pos >= p->farthest_pos) {
        p->farthest_pos = pos;
        p->farthest_exp = exp;
    }
}

static const Token *tok_at(const PegParser *p, uint32_t pos) {
    if (pos >= p->ts->ntoks) return &p->ts->toks[p->ts->ntoks - 1];
    return &p->ts->toks[pos];
}

static bool match_lit_token(const PegParser *p, const Token *tok, const char *lit) {
    if (tok->kind == TOK_EOF || tok->kind == TOK_STRING ||
        tok->kind == TOK_CHAR || tok->kind == TOK_INT || tok->kind == TOK_FLOAT ||
        tok->kind == TOK_INDENT || tok->kind == TOK_DEDENT || tok->kind == TOK_NEWLINE) {
        return false;
    }
    if (p->spec->policy.case_sensitive) {
        return strcmp(tok->text, lit) == 0;
    }
    const char *lc = intern_lower_n(&p->spec->intern, lit, strlen(lit));
    return tok->canon == lc || strcmp(tok->canon, lc) == 0;
}

static int32_t find_op_table(const PmlSpec *spec, const char *name) {
    for (uint32_t i = 0; i < spec->nops; i++) {
        if (strcmp(spec->ops[i].rule_name, name) == 0) return (int32_t)i;
    }
    return -1;
}

static int32_t find_rule_id(const PmlSpec *spec, const char *name) {
    for (uint32_t i = 0; i < spec->nrules; i++) {
        if (strcmp(spec->rules[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

typedef struct BindList {
    EnvBinding items[64];
    uint32_t count;
} BindList;

static void bind_set(BindList *bl, const char *name, Node *val) {
    for (uint32_t i = 0; i < bl->count; i++) {
        if (bl->items[i].name == name || strcmp(bl->items[i].name, name) == 0) {
            bl->items[i].val = val;
            return;
        }
    }
    if (bl->count < 64) {
        bl->items[bl->count].name = name;
        bl->items[bl->count].val = val;
        bl->count++;
    }
}

static bool parse_peg(PegParser *p, const PegExpr *e, uint32_t *pos,
                      BindList *binds, Node **out_node);
static bool parse_rule_by_id(PegParser *p, uint32_t rule_id, uint32_t *pos, Node **out_node);
static bool parse_op_expr(PegParser *p, uint32_t op_idx, int32_t min_prec,
                          uint32_t *pos, Node **out_node);

static bool parse_rule_by_name(PegParser *p, const char *name, int32_t cached_id,
                               int32_t min_prec, uint32_t *pos, Node **out_node) {
    if (cached_id >= 0) {
        return parse_rule_by_id(p, (uint32_t)cached_id, pos, out_node);
    }
    int32_t op_idx = find_op_table(p->spec, name);
    if (op_idx >= 0) {
        return parse_op_expr(p, (uint32_t)op_idx, min_prec, pos, out_node);
    }
    int32_t rid = find_rule_id(p->spec, name);
    if (rid >= 0) {
        return parse_rule_by_id(p, (uint32_t)rid, pos, out_node);
    }
    fprintf(p->err, "%s: internal error: undefined grammar rule '%s'\n", p->filename, name);
    return false;
}

static bool parse_rule_by_id(PegParser *p, uint32_t rule_id, uint32_t *pos, Node **out_node) {
    uint32_t start = *pos;
    uint64_t key = ((uint64_t)rule_id << 32) | (uint64_t)start;
    MemoSlot *ms = memo_lookup(p, key);
    if (ms) {
        if (ms->state == 1) {
            *pos = ms->end_pos;
            *out_node = ms->node;
            return true;
        }
        return false;
    }

    const GrammarRule *rule = &p->spec->rules[rule_id];
    const Token *st_tok = tok_at(p, start);
    uint32_t saved_types = p->known_types ? p->known_types->count : 0;
    for (uint32_t a = 0; a < rule->narms; a++) {
        uint32_t cur = start;
        BindList binds;
        binds.count = 0;
        Node *ignored = NULL;
        if (parse_peg(p, rule->arms[a].expr, &cur, &binds, &ignored)) {
            const char *gs_k[32];
            const char *gs_v[32];
            uint32_t n_gs = 0;
            Node *res = eval_tmpl(p->spec, rule->arms[a].action,
                                  binds.items, binds.count,
                                  &p->spec->gensym_counter, gs_k, gs_v, &n_gs,
                                  st_tok->line, st_tok->col);
            uint32_t before_reg = p->known_types ? p->known_types->count : 0;
            register_types_from_node(p, res);
            if (!p->known_types || p->known_types->count == before_reg) {
                memo_store(p, key, true, cur, res);
            }
            *pos = cur;
            *out_node = res;
            return true;
        }
        known_types_rollback(p, saved_types);
    }

    memo_store(p, key, false, start, NULL);
    return false;
}

static bool parse_op_expr(PegParser *p, uint32_t op_idx, int32_t min_prec,
                          uint32_t *pos, Node **out_node) {
    uint32_t start = *pos;
    bool can_memo = (min_prec >= 0 && min_prec < 1024);
    uint64_t key = 0;
    if (can_memo) {
        key = ((uint64_t)(p->spec->nrules + 1u + op_idx * 1024u + (uint32_t)min_prec) << 32) | (uint64_t)start;
        MemoSlot *ms = memo_lookup(p, key);
        if (ms) {
            if (ms->state == 1) {
                *pos = ms->end_pos;
                *out_node = ms->node;
                return true;
            }
            return false;
        }
    }

    const OpTable *ot = &p->spec->ops[op_idx];
    const Token *st_tok = tok_at(p, start);
    uint32_t cur = start;
    Node *lhs = NULL;
    bool got_lhs = false;

    /* 1. Try prefix operators */
    uint32_t saved_op_types = p->known_types ? p->known_types->count : 0;
    for (uint32_t a = 0; a < ot->narms; a++) {
        if (ot->arms[a].assoc != OP_PREFIX) continue;
        uint32_t try_pos = start;
        BindList binds;
        binds.count = 0;
        Node *ignored = NULL;
        if (parse_peg(p, ot->arms[a].expr, &try_pos, &binds, &ignored)) {
            Node *rhs = NULL;
            if (parse_op_expr(p, op_idx, ot->arms[a].prec, &try_pos, &rhs)) {
                bind_set(&binds, intern_s(&p->spec->intern, "rhs"), rhs);
                const char *gs_k[32];
                const char *gs_v[32];
                uint32_t n_gs = 0;
                lhs = eval_tmpl(p->spec, ot->arms[a].action,
                                binds.items, binds.count,
                                &p->spec->gensym_counter, gs_k, gs_v, &n_gs,
                                st_tok->line, st_tok->col);
                cur = try_pos;
                got_lhs = true;
                break;
            }
        }
        known_types_rollback(p, saved_op_types);
    }

    /* 2. Otherwise parse atom rule */
    if (!got_lhs) {
        int32_t atom_id = find_rule_id(p->spec, ot->atom_rule);
        if (atom_id < 0) atom_id = find_rule_id(p->spec, "atom");
        if (atom_id < 0) atom_id = find_rule_id(p->spec, "primary");
        if (atom_id < 0 || !parse_rule_by_id(p, (uint32_t)atom_id, &cur, &lhs)) {
            if (can_memo) memo_store(p, key, false, start, NULL);
            return false;
        }
    }

    /* 3. Pratt loop for postfix and infix operators */
    int32_t cur_min = min_prec;
    int32_t forbid_prec = -1;
    for (;;) {
        bool matched = false;
        for (uint32_t a = 0; a < ot->narms; a++) {
            const OpArm *arm = &ot->arms[a];
            if (arm->assoc == OP_PREFIX) continue;
            if (arm->prec < cur_min) continue;
            if (arm->prec == forbid_prec) continue;

            uint32_t try_pos = cur;
            uint32_t before_arm_types = p->known_types ? p->known_types->count : 0;
            const Token *op_tok = tok_at(p, try_pos);
            BindList binds;
            binds.count = 0;
            Node *ignored = NULL;
            if (!parse_peg(p, arm->expr, &try_pos, &binds, &ignored)) {
                known_types_rollback(p, before_arm_types);
                continue;
            }

            if (arm->assoc == OP_POSTFIX) {
                bind_set(&binds, intern_s(&p->spec->intern, "lhs"), lhs);
                const char *gs_k[32];
                const char *gs_v[32];
                uint32_t n_gs = 0;
                lhs = eval_tmpl(p->spec, arm->action,
                                binds.items, binds.count,
                                &p->spec->gensym_counter, gs_k, gs_v, &n_gs,
                                op_tok->line, op_tok->col);
                cur = try_pos;
                matched = true;
                break;
            } else {
                int32_t rhs_min = (arm->assoc == OP_RIGHT) ? arm->prec : (arm->prec + 1);
                Node *rhs = NULL;
                if (!parse_op_expr(p, op_idx, rhs_min, &try_pos, &rhs)) {
                    known_types_rollback(p, before_arm_types);
                    continue;
                }
                bind_set(&binds, intern_s(&p->spec->intern, "lhs"), lhs);
                bind_set(&binds, intern_s(&p->spec->intern, "rhs"), rhs);
                const char *gs_k[32];
                const char *gs_v[32];
                uint32_t n_gs = 0;
                lhs = eval_tmpl(p->spec, arm->action,
                                binds.items, binds.count,
                                &p->spec->gensym_counter, gs_k, gs_v, &n_gs,
                                op_tok->line, op_tok->col);
                cur = try_pos;
                forbid_prec = (arm->assoc == OP_NON) ? arm->prec : -1;
                matched = true;
                break;
            }
        }
        if (!matched) break;
    }

    if (can_memo) memo_store(p, key, true, cur, lhs);
    *pos = cur;
    *out_node = lhs;
    return true;
}

static bool parse_peg(PegParser *p, const PegExpr *e, uint32_t *pos,
                      BindList *binds, Node **out_node) {
    uint32_t start = *pos;
    Node *val = NULL;
    bool ok = false;

    switch (e->kind) {
    case PEG_LIT: {
        const Token *tok = tok_at(p, start);
        if (match_lit_token(p, tok, e->text)) {
            (*pos)++;
            val = node_str(&p->spec->arena, tok->text);
            val->line = tok->line;
            val->col = tok->col;
            ok = true;
        } else {
            note_fail(p, start, e->text);
        }
        break;
    }
    case PEG_BUILTIN: {
        const Token *tok = tok_at(p, start);
        switch (e->btok) {
        case BTOK_IDENT:
            if (tok->kind == TOK_IDENT) {
                (*pos)++;
                val = node_str(&p->spec->arena, tok->text);
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "identifier");
            }
            break;
        case BTOK_WORD:
            if (tok->kind == TOK_IDENT || tok->kind == TOK_TYPE_KW) {
                (*pos)++;
                val = node_str(&p->spec->arena, tok->text);
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "word");
            }
            break;
        case BTOK_INT_LIT:
            if (tok->kind == TOK_INT) {
                (*pos)++;
                val = node_int(&p->spec->arena, tok->ival);
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "integer literal");
            }
            break;
        case BTOK_FLOAT_LIT:
            if (tok->kind == TOK_FLOAT) {
                (*pos)++;
                val = node_float(&p->spec->arena, tok->fval);
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "float literal");
            }
            break;
        case BTOK_STRING_LIT:
            if (tok->kind == TOK_STRING) {
                (*pos)++;
                val = node_str(&p->spec->arena, tok->text);
                val->ival = tok->ival; /* preserve exact byte length */
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "string literal");
            }
            break;
        case BTOK_CHAR_LIT:
            if (tok->kind == TOK_CHAR) {
                (*pos)++;
                val = node_int(&p->spec->arena, tok->ival);
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "char literal");
            }
            break;
        case BTOK_TYPE_KEYWORD:
            if (tok->kind == TOK_TYPE_KW ||
                (tok->kind == TOK_KEYWORD && tok->type_idx < p->spec->ntypes &&
                 strcmp(p->spec->types[tok->type_idx].keyword, tok->canon) == 0)) {
                (*pos)++;
                const char *gs_k[8];
                const char *gs_v[8];
                uint32_t n_gs = 0;
                val = eval_tmpl(p->spec, p->spec->types[tok->type_idx].tmpl,
                                NULL, 0, &p->spec->gensym_counter, gs_k, gs_v, &n_gs,
                                tok->line, tok->col);
                ok = true;
            } else {
                note_fail(p, start, "type keyword");
            }
            break;
        case BTOK_TYPE_NAME:
            if (tok->kind == TOK_IDENT && known_types_has(p, tok->canon)) {
                (*pos)++;
                val = node_str(&p->spec->arena, tok->text);
                val->line = tok->line;
                val->col = tok->col;
                ok = true;
            } else {
                note_fail(p, start, "type name");
            }
            break;
        case BTOK_INDENT:
            if (tok->kind == TOK_INDENT) { (*pos)++; val = node_new(&p->spec->arena, NODE_NONE, 0); ok = true; }
            else note_fail(p, start, "INDENT");
            break;
        case BTOK_DEDENT:
            if (tok->kind == TOK_DEDENT) { (*pos)++; val = node_new(&p->spec->arena, NODE_NONE, 0); ok = true; }
            else note_fail(p, start, "DEDENT");
            break;
        case BTOK_NEWLINE:
            if (tok->kind == TOK_NEWLINE) { (*pos)++; val = node_new(&p->spec->arena, NODE_NONE, 0); ok = true; }
            else note_fail(p, start, "NEWLINE");
            break;
        case BTOK_EOF:
            if (tok->kind == TOK_EOF) { val = node_new(&p->spec->arena, NODE_NONE, 0); ok = true; }
            else note_fail(p, start, "EOF");
            break;
        }
        break;
    }
    case PEG_CUSTOM_TOK: {
        const Token *tok = tok_at(p, start);
        if (tok->kind == TOK_CUSTOM && tok->type_idx == e->custom_idx) {
            (*pos)++;
            val = node_str(&p->spec->arena, tok->text);
            val->line = tok->line;
            val->col = tok->col;
            ok = true;
        } else {
            note_fail(p, start, e->text);
        }
        break;
    }
    case PEG_RULE: {
        ok = parse_rule_by_name(p, e->text, e->rule_id, e->min_prec, pos, &val);
        break;
    }
    case PEG_SEQ: {
        uint32_t cur = start;
        uint32_t saved_binds = binds->count;
        uint32_t saved_types = p->known_types ? p->known_types->count : 0;
        Node *last_nonlit = NULL;
        Node *last_any = NULL;
        ok = true;
        for (uint32_t i = 0; i < e->nitems; i++) {
            Node *sub = NULL;
            if (!parse_peg(p, e->items[i], &cur, binds, &sub)) {
                ok = false;
                break;
            }
            if (sub) {
                last_any = sub;
                if (e->items[i]->kind != PEG_LIT) last_nonlit = sub;
            }
        }
        if (ok) {
            *pos = cur;
            val = last_nonlit ? last_nonlit : last_any;
        } else {
            binds->count = saved_binds;
            known_types_rollback(p, saved_types);
            *pos = start;
        }
        break;
    }
    case PEG_CHOICE: {
        uint32_t saved_types = p->known_types ? p->known_types->count : 0;
        for (uint32_t i = 0; i < e->nitems; i++) {
            uint32_t cur = start;
            uint32_t saved_binds = binds->count;
            Node *sub = NULL;
            if (parse_peg(p, e->items[i], &cur, binds, &sub)) {
                *pos = cur;
                val = sub;
                ok = true;
                break;
            }
            binds->count = saved_binds;
            known_types_rollback(p, saved_types);
        }
        break;
    }
    case PEG_OPT: {
        uint32_t cur = start;
        uint32_t saved_binds = binds->count;
        uint32_t saved_types = p->known_types ? p->known_types->count : 0;
        Node *sub = NULL;
        if (parse_peg(p, e->items[0], &cur, binds, &sub)) {
            *pos = cur;
            val = sub;
        } else {
            binds->count = saved_binds;
            known_types_rollback(p, saved_types);
            val = NULL;
        }
        ok = true;
        break;
    }
    case PEG_STAR:
    case PEG_PLUS: {
        uint32_t cap = 16;
        Node **list = (Node **)malloc(sizeof(Node *) * cap);
        if (!list) abort();
        uint32_t count = 0;
        uint32_t cur = start;
        for (;;) {
            uint32_t before = cur;
            uint32_t before_types = p->known_types ? p->known_types->count : 0;
            BindList sub_binds;
            sub_binds.count = 0;
            Node *sub = NULL;
            if (!parse_peg(p, e->items[0], &cur, &sub_binds, &sub)) {
                known_types_rollback(p, before_types);
                cur = before;
                break;
            }
            if (cur == before) break; /* guard against zero-width infinite loop */
            if (count >= cap) {
                cap *= 2;
                list = (Node **)realloc(list, sizeof(Node *) * cap);
                if (!list) abort();
            }
            list[count++] = sub;
        }
        if (e->kind == PEG_PLUS && count == 0) {
            free(list);
            *pos = start;
            ok = false;
        } else {
            Node *ln = node_new(&p->spec->arena, NODE_LIST, count);
            if (count > 0) memcpy(ln->kids, list, sizeof(Node *) * count);
            free(list);
            *pos = cur;
            val = ln;
            ok = true;
        }
        break;
    }
    case PEG_SEP:
    case PEG_SEP_PLUS: {
        uint32_t cap = 16;
        Node **list = (Node **)malloc(sizeof(Node *) * cap);
        if (!list) abort();
        uint32_t count = 0;
        uint32_t cur = start;

        BindList sub_binds;
        sub_binds.count = 0;
        Node *first = NULL;
        uint32_t before_first_types = p->known_types ? p->known_types->count : 0;
        if (parse_peg(p, e->items[0], &cur, &sub_binds, &first)) {
            list[count++] = first;
            for (;;) {
                uint32_t after_sep = cur;
                uint32_t before_step_types = p->known_types ? p->known_types->count : 0;
                if (e->sep_expr) {
                    sub_binds.count = 0;
                    Node *sep_ign = NULL;
                    if (!parse_peg(p, e->sep_expr, &after_sep, &sub_binds, &sep_ign)) {
                        known_types_rollback(p, before_step_types);
                        break;
                    }
                    if (after_sep == cur) break;
                } else {
                    const Token *dt = tok_at(p, cur);
                    if (!match_lit_token(p, dt, e->text)) break;
                    after_sep = cur + 1;
                }
                uint32_t after_item = after_sep;
                sub_binds.count = 0;
                Node *nxt = NULL;
                if (!parse_peg(p, e->items[0], &after_item, &sub_binds, &nxt)) {
                    known_types_rollback(p, before_step_types);
                    if (e->allow_trailing_sep) {
                        cur = after_sep; /* consume trailing separator */
                    }
                    break;
                }
                cur = after_item;
                if (count >= cap) {
                    cap *= 2;
                    list = (Node **)realloc(list, sizeof(Node *) * cap);
                    if (!list) abort();
                }
                list[count++] = nxt;
            }
        } else {
            known_types_rollback(p, before_first_types);
        }
        if (e->kind == PEG_SEP_PLUS && count == 0) {
            free(list);
            *pos = start;
            ok = false;
        } else {
            Node *ln = node_new(&p->spec->arena, NODE_LIST, count);
            if (count > 0) memcpy(ln->kids, list, sizeof(Node *) * count);
            free(list);
            *pos = cur;
            val = ln;
            ok = true;
        }
        break;
    }
    case PEG_AND: {
        uint32_t cur = start;
        uint32_t saved_types = p->known_types ? p->known_types->count : 0;
        BindList sub_binds;
        sub_binds.count = 0;
        Node *sub = NULL;
        ok = parse_peg(p, e->items[0], &cur, &sub_binds, &sub);
        known_types_rollback(p, saved_types);
        *pos = start;
        val = NULL;
        break;
    }
    case PEG_NOT: {
        uint32_t cur = start;
        uint32_t saved_types = p->known_types ? p->known_types->count : 0;
        uint32_t saved_fpos = p->farthest_pos;
        const char *saved_fexp = p->farthest_exp;
        BindList sub_binds;
        sub_binds.count = 0;
        Node *sub = NULL;
        ok = !parse_peg(p, e->items[0], &cur, &sub_binds, &sub);
        known_types_rollback(p, saved_types);
        p->farthest_pos = saved_fpos;
        p->farthest_exp = saved_fexp;
        *pos = start;
        val = NULL;
        break;
    }
    }

    if (ok && e->bind_name) {
        bind_set(binds, e->bind_name, val);
    }
    if (out_node) *out_node = val;
    return ok;
}

Node *boot_parse_source_with_types(PmlSpec *spec, const TokenStream *ts, const char *filename,
                                   TypeNameSet *known_types, FILE *err) {
    if (!spec->start_rule) {
        fprintf(err, "%s: pml spec has no 'grammar start = <rule>'\n", filename);
        return NULL;
    }
    int32_t start_id = find_rule_id(spec, spec->start_rule);
    if (start_id < 0) {
        fprintf(err, "%s: start rule '%s' not defined\n", filename, spec->start_rule);
        return NULL;
    }

    TypeNameSet local_types;
    memset(&local_types, 0, sizeof(local_types));

    PegParser p;
    memset(&p, 0, sizeof(p));
    p.spec = spec;
    p.ts = ts;
    p.filename = filename;
    p.err = err;
    p.known_types = known_types ? known_types : &local_types;
    memo_init(&p, ts->ntoks * 4 + 1024);

    uint32_t pos = 0;
    Node *root = NULL;
    bool ok = parse_rule_by_id(&p, (uint32_t)start_id, &pos, &root);

    if (!ok) {
        const Token *ft = tok_at(&p, p.farthest_pos);
        fprintf(err, "%s:%u:%u: parse error: unexpected token '%s'%s%s\n",
                filename, ft->line, ft->col,
                ft->text ? ft->text : "<eof>",
                p.farthest_exp ? ", expected " : "",
                p.farthest_exp ? p.farthest_exp : "");
        free(p.memo);
        free(local_types.names);
        return NULL;
    }

    const Token *rem = tok_at(&p, pos);
    if (rem->kind != TOK_EOF) {
        const Token *ft = (p.farthest_pos > pos) ? tok_at(&p, p.farthest_pos) : rem;
        fprintf(err, "%s:%u:%u: parse error: unexpected trailing token '%s'\n",
                filename, ft->line, ft->col, ft->text ? ft->text : "?");
        free(p.memo);
        free(local_types.names);
        return NULL;
    }

    free(p.memo);
    free(local_types.names);
    return root;
}

Node *boot_parse_source(PmlSpec *spec, const TokenStream *ts, const char *filename, FILE *err) {
    return boot_parse_source_with_types(spec, ts, filename, NULL, err);
}
