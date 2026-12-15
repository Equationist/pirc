/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "ir/parser.h"
#include "ir/lexer.h"
#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "common/symset.h"
#include "lower/lower.h"
#include "target/target.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Pending Fixup Records (for forward block/value/call/sig refs)
 * ========================================================================= */

typedef struct {
    PirFuncId   func_idx;
    PirInstId   inst_idx;
    int         which_target; /* 0, 1, or >= 2 for switch_cases[which-2] */
    const char *label;
    uint32_t    line;
} PendingTarget;

typedef struct {
    PirFuncId   func_idx;
    PirBlockId  use_block;
    PirInstId   inst_idx;
    int         which_target; /* -1 = inst->operands, else target args */
    uint32_t    op_idx;
    const char *name;
    uint32_t    line;
} PendingValRef;

typedef struct {
    PirFuncId   func_idx;
    PirInstId   inst_idx;
    const char *sig_name;
    uint32_t    line;
} PendingSigRef;

typedef struct {
    PirLexer   lex;
    PirToken   cur;
    PirToken   peek;
    bool       has_peek;
    PirModule *mod;
    PirDiag   *diag;
    bool      *agg_defined;     /* Dynamically sized bitmap of defined named aggregates */
    uint32_t   agg_defined_cap;
    uint32_t   type_depth;
    uint32_t  *val_ht_head;     /* Per-function O(1) hash table for define_value() */
    uint32_t  *val_ht_next;
    uint32_t   val_ht_cap;
    uint32_t   val_ht_next_cap;
    PirSymSet  blk_syms;        /* Per-function O(1) set for duplicate block labels */
    PirSymMap  dbg_map;         /* Module-wide O(1) map from !name -> PirDbgId */
    PIR_VEC(PendingTarget) pending_targets;
    PIR_VEC(PendingValRef) pending_vals;
    PIR_VEC(PendingSigRef) pending_sigs;
} Parser;

static void parser_reset_fn_tables(Parser *p) {
    if (p->val_ht_cap > 4096u) {
        free(p->val_ht_head);
        p->val_ht_head = NULL;
        p->val_ht_cap  = 0u;
    }
    if (p->val_ht_cap == 0u) {
        p->val_ht_cap  = 64u;
        p->val_ht_head = (uint32_t *)malloc((size_t)p->val_ht_cap * sizeof(uint32_t));
        if (!p->val_ht_head) abort();
    }
    for (uint32_t i = 0u; i < p->val_ht_cap; ++i) p->val_ht_head[i] = PIR_INVALID_ID;
    pir_symset_clear(&p->blk_syms);
}

static PirType default_ptr_int_type(const PirModule *mod) {
    PirTargetSpec ts;
    if (mod->target_triple && strcmp(mod->target_triple, "generic") != 0 &&
        pir_target_from_triple(mod->target_triple, &ts)) {
        return pir_type_scalar(pir_ptr_int_scalar(ts.ptr_bytes));
    }
    return pir_type_scalar(PIR_SCALAR_IPTR);
}

static bool is_agg_defined(const Parser *p, PirTypeId id) {
    return id < p->agg_defined_cap && p->agg_defined[id];
}

static void mark_agg_defined(Parser *p, PirTypeId id) {
    if (id >= p->agg_defined_cap) {
        uint32_t ncap = p->agg_defined_cap ? p->agg_defined_cap : 64u;
        while (ncap <= id) ncap *= 2u;
        bool *nb = (bool *)realloc(p->agg_defined, (size_t)ncap * sizeof(bool));
        if (!nb) abort();
        memset(nb + p->agg_defined_cap, 0, (size_t)(ncap - p->agg_defined_cap) * sizeof(bool));
        p->agg_defined = nb;
        p->agg_defined_cap = ncap;
    }
    p->agg_defined[id] = true;
}

static void advance_tok(Parser *p) {
    if (p->has_peek) {
        p->cur = p->peek;
        p->has_peek = false;
    } else {
        p->cur = pir_lexer_next(&p->lex);
    }
}

static const PirToken *peek_tok(Parser *p) {
    if (!p->has_peek) {
        p->peek = pir_lexer_next(&p->lex);
        p->has_peek = true;
    }
    return &p->peek;
}

static void skip_newlines(Parser *p) {
    while (p->cur.kind == TOK_NEWLINE) {
        advance_tok(p);
    }
}

static bool match_tok(Parser *p, PirTokKind k) {
    if (p->cur.kind == k) {
        advance_tok(p);
        return true;
    }
    return false;
}

static bool expect_tok(Parser *p, PirTokKind k, const char *what) {
    if (p->cur.kind == k) {
        advance_tok(p);
        return true;
    }
    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected %s", what);
    return false;
}

static bool is_ident(const Parser *p, const char *s) {
    return p->cur.kind == TOK_IDENT && p->cur.text && strcmp(p->cur.text, s) == 0;
}

static bool is_directive(const Parser *p, const char *s) {
    return p->cur.kind == TOK_DOT_IDENT && !p->cur.attached &&
           p->cur.text && strcmp(p->cur.text, s) == 0;
}

static bool is_block_label_start(Parser *p) {
    if (p->cur.kind != TOK_IDENT) return false;
    const PirToken *nxt = peek_tok(p);
    return nxt->kind == TOK_COLON || nxt->kind == TOK_LPAREN;
}

static PirDbgId intern_dbg_id(Parser *p, const char *name, uint32_t line) {
    uint32_t id = 0u;
    if (pir_symmap_get(&p->dbg_map, name, &id)) {
        return id;
    }
    id = p->mod->dbg_recs.len;
    PirDbgRec rec;
    memset(&rec, 0, sizeof(rec));
    rec.id_name  = name;
    rec.kind     = PIR_DBG_NONE;
    rec.src_line = line;
    PIR_VEC_PUSH(&p->mod->dbg_recs, rec);
    pir_symmap_put_if_absent(&p->dbg_map, name, id);
    return id;
}

static bool parse_dbg_ref(Parser *p, PirDbgId *out) {
    if (p->cur.kind != TOK_META) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected debug metadata '!id'");
        return false;
    }
    *out = intern_dbg_id(p, p->cur.text, p->cur.line);
    advance_tok(p);
    return true;
}

static uint64_t encode_float_bits_tok(double v, float vf, bool has_f32, PirType ty) {
    PirScalarType sc = (ty.kind == PIR_TYPE_VECTOR)
                       ? pir_vec_elem_scalar(ty.u.vec)
                       : (ty.kind == PIR_TYPE_SCALAR ? ty.u.scalar : PIR_SCALAR_F64);
    if (sc == PIR_SCALAR_F16) {
        uint64_t b64 = 0u;
        memcpy(&b64, &v, sizeof(b64));
        return (uint64_t)pir_f64_to_f16_bits(b64);
    }
    if (sc == PIR_SCALAR_F32) {
        float f = has_f32 ? vf : (float)v;
        uint32_t bits = 0u;
        memcpy(&bits, &f, sizeof(bits));
        return (uint64_t)bits;
    }
    uint64_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static uint64_t encode_float_bits(double v, PirType ty) {
    return encode_float_bits_tok(v, 0.0f, false, ty);
}

/* =========================================================================
 * Type & Keyword Lookup Tables
 * ========================================================================= */

static bool parse_builtin_type_name(const char *s, PirType *out) {
    static const struct { const char *name; PirScalarType sc; } scalars[] = {
        { "void",    PIR_SCALAR_VOID   },
        { "i8",      PIR_SCALAR_I8     },
        { "i16",     PIR_SCALAR_I16    },
        { "i32",     PIR_SCALAR_I32    },
        { "i64",     PIR_SCALAR_I64    },
        { "i128",    PIR_SCALAR_I128   },
        { "iptr",    PIR_SCALAR_IPTR   },
        { "f16",     PIR_SCALAR_F16    },
        { "f32",     PIR_SCALAR_F32    },
        { "f64",     PIR_SCALAR_F64    },
        { "ptr",     PIR_SCALAR_PTR    },
        { "va_list", PIR_SCALAR_VALIST }
    };
    for (size_t i = 0u; i < sizeof(scalars) / sizeof(scalars[0]); ++i) {
        if (strcmp(s, scalars[i].name) == 0) {
            *out = pir_type_scalar(scalars[i].sc);
            return true;
        }
    }
    static const struct { const char *name; PirVecType vec; } vecs[] = {
        { "v8i8",   PIR_VEC_V8I8   }, { "v4i16",  PIR_VEC_V4I16  },
        { "v2i32",  PIR_VEC_V2I32  }, { "v2f32",  PIR_VEC_V2F32  },
        { "v16i8",  PIR_VEC_V16I8  }, { "v8i16",  PIR_VEC_V8I16  },
        { "v4i32",  PIR_VEC_V4I32  }, { "v2i64",  PIR_VEC_V2I64  },
        { "v4f32",  PIR_VEC_V4F32  }, { "v2f64",  PIR_VEC_V2F64  },
        { "v32i8",  PIR_VEC_V32I8  }, { "v16i16", PIR_VEC_V16I16 },
        { "v8i32",  PIR_VEC_V8I32  }, { "v4i64",  PIR_VEC_V4I64  },
        { "v8f32",  PIR_VEC_V8F32  }, { "v4f64",  PIR_VEC_V4F64  },
        { "v64i8",  PIR_VEC_V64I8  }, { "v32i16", PIR_VEC_V32I16 },
        { "v16i32", PIR_VEC_V16I32 }, { "v8i64",  PIR_VEC_V8I64  },
        { "v16f32", PIR_VEC_V16F32 }, { "v8f64",  PIR_VEC_V8F64  }
    };
    for (size_t i = 0u; i < sizeof(vecs) / sizeof(vecs[0]); ++i) {
        if (strcmp(s, vecs[i].name) == 0) {
            *out = pir_type_vec(vecs[i].vec);
            return true;
        }
    }
    return false;
}

static PirTypeId intern_named_agg(Parser *p, const char *name, uint32_t line) {
    for (uint32_t i = 0u; i < p->mod->agg_types.len; ++i) {
        if (p->mod->agg_types.data[i].name && strcmp(p->mod->agg_types.data[i].name, name) == 0) {
            return i;
        }
    }
    PirAggDef def;
    memset(&def, 0, sizeof(def));
    def.name     = name;
    def.src_line = line;
    PirTypeId id = p->mod->agg_types.len;
    PIR_VEC_PUSH(&p->mod->agg_types, def);
    return id;
}

static PirTypeId intern_anon_array(Parser *p, uint64_t len, PirType elem, uint32_t line) {
    for (uint32_t i = 0u; i < p->mod->agg_types.len; ++i) {
        const PirAggDef *d = &p->mod->agg_types.data[i];
        if (!d->name && d->kind == PIR_AGG_ARRAY && d->array_len == len &&
            pir_type_eq(d->elem_type, elem)) {
            return i;
        }
    }
    PirAggDef def;
    memset(&def, 0, sizeof(def));
    def.name      = NULL;
    def.src_line  = line;
    def.kind      = PIR_AGG_ARRAY;
    def.elem_type = elem;
    def.array_len = len;
    PirTypeId id  = p->mod->agg_types.len;
    PIR_VEC_PUSH(&p->mod->agg_types, def);
    mark_agg_defined(p, id);
    return id;
}

static bool parse_opt_ptr_addrspace(Parser *p, PirType *ty) {
    if (ty->kind == PIR_TYPE_SCALAR && ty->u.scalar == PIR_SCALAR_PTR &&
        p->cur.kind == TOK_LPAREN && p->cur.attached) {
        advance_tok(p);
        if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
            p->cur.int_lo > 65535u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected address space 0..65535 in ptr(N)");
            return false;
        }
        ty->addrspace = (uint16_t)p->cur.int_lo;
        advance_tok(p);
        if (!expect_tok(p, TOK_RPAREN, "')'")) return false;
    }
    return true;
}

static bool parse_type(Parser *p, PirType *out) {
    if (p->type_depth >= 256u) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "type nesting depth exceeds limit (256)");
        return false;
    }
    p->type_depth++;
    bool ok = false;
    if (p->cur.kind == TOK_IDENT) {
        if (strcmp(p->cur.text, "array") == 0) {
            uint32_t line = p->cur.line;
            advance_tok(p);
            if (!expect_tok(p, TOK_LPAREN, "'('")) goto done;
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected array length integer");
                goto done;
            }
            uint64_t alen = p->cur.int_lo;
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) goto done;
            PirType elem;
            if (!parse_type(p, &elem)) goto done;
            if (!expect_tok(p, TOK_RPAREN, "')'")) goto done;
            *out = pir_type_agg(intern_anon_array(p, alen, elem, line));
            ok = true;
            goto done;
        }
        if (parse_builtin_type_name(p->cur.text, out)) {
            advance_tok(p);
            ok = parse_opt_ptr_addrspace(p, out);
            goto done;
        }
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown type '%s'", p->cur.text);
        goto done;
    }
    if (p->cur.kind == TOK_GLOBAL) {
        PirTypeId id = intern_named_agg(p, p->cur.text, p->cur.line);
        advance_tok(p);
        *out = pir_type_agg(id);
        ok = true;
        goto done;
    }
    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected type");
done:
    p->type_depth--;
    return ok;
}

static bool parse_opcode_name(const char *s, PirOpcode *out) {
    static const struct { const char *name; PirOpcode op; } tbl[] = {
        { "const",           PIR_OP_CONST           },
        { "copy",            PIR_OP_COPY            },
        { "addr",            PIR_OP_ADDR            },
        { "add",             PIR_OP_ADD             },
        { "sub",             PIR_OP_SUB             },
        { "mul",             PIR_OP_MUL             },
        { "div_s",           PIR_OP_DIV_S           },
        { "div_u",           PIR_OP_DIV_U           },
        { "rem_s",           PIR_OP_REM_S           },
        { "rem_u",           PIR_OP_REM_U           },
        { "neg",             PIR_OP_NEG             },
        { "not",             PIR_OP_NOT             },
        { "abs",             PIR_OP_ABS             },
        { "min_s",           PIR_OP_MIN_S           },
        { "min_u",           PIR_OP_MIN_U           },
        { "max_s",           PIR_OP_MAX_S           },
        { "max_u",           PIR_OP_MAX_U           },
        { "add_sat_s",       PIR_OP_ADD_SAT_S       },
        { "add_sat_u",       PIR_OP_ADD_SAT_U       },
        { "sub_sat_s",       PIR_OP_SUB_SAT_S       },
        { "sub_sat_u",       PIR_OP_SUB_SAT_U       },
        { "add_ovf_s",       PIR_OP_ADD_OVF_S       },
        { "add_ovf_u",       PIR_OP_ADD_OVF_U       },
        { "sub_ovf_s",       PIR_OP_SUB_OVF_S       },
        { "sub_ovf_u",       PIR_OP_SUB_OVF_U       },
        { "mul_ovf_s",       PIR_OP_MUL_OVF_S       },
        { "mul_ovf_u",       PIR_OP_MUL_OVF_U       },
        { "mul_wide_u",      PIR_OP_MUL_WIDE_U      },
        { "mul_wide_s",      PIR_OP_MUL_WIDE_S      },
        { "add_carry",       PIR_OP_ADD_CARRY       },
        { "sub_borrow",      PIR_OP_SUB_BORROW      },
        { "and",             PIR_OP_AND             },
        { "or",              PIR_OP_OR              },
        { "xor",             PIR_OP_XOR             },
        { "shl",             PIR_OP_SHL             },
        { "shr",             PIR_OP_SHR             },
        { "sar",             PIR_OP_SAR             },
        { "rotl",            PIR_OP_ROTL            },
        { "rotr",            PIR_OP_ROTR            },
        { "clz",             PIR_OP_CLZ             },
        { "ctz",             PIR_OP_CTZ             },
        { "popcnt",          PIR_OP_POPCNT          },
        { "bswap",           PIR_OP_BSWAP           },
        { "bitrev",          PIR_OP_BITREV          },
        { "fadd",            PIR_OP_FADD            },
        { "fsub",            PIR_OP_FSUB            },
        { "fmul",            PIR_OP_FMUL            },
        { "fdiv",            PIR_OP_FDIV            },
        { "fneg",            PIR_OP_FNEG            },
        { "fabs",            PIR_OP_FABS            },
        { "fmin",            PIR_OP_FMIN            },
        { "fmax",            PIR_OP_FMAX            },
        { "fsqrt",           PIR_OP_FSQRT           },
        { "fma",             PIR_OP_FMA             },
        { "floor",           PIR_OP_FLOOR           },
        { "ceil",            PIR_OP_CEIL            },
        { "ftrunc",          PIR_OP_FTRUNC          },
        { "round",           PIR_OP_ROUND           },
        { "cmp_eq",          PIR_OP_CMP_EQ          },
        { "cmp_ne",          PIR_OP_CMP_NE          },
        { "cmp_lt_s",        PIR_OP_CMP_LT_S        },
        { "cmp_lt_u",        PIR_OP_CMP_LT_U        },
        { "cmp_le_s",        PIR_OP_CMP_LE_S        },
        { "cmp_le_u",        PIR_OP_CMP_LE_U        },
        { "cmp_gt_s",        PIR_OP_CMP_GT_S        },
        { "cmp_gt_u",        PIR_OP_CMP_GT_U        },
        { "cmp_ge_s",        PIR_OP_CMP_GE_S        },
        { "cmp_ge_u",        PIR_OP_CMP_GE_U        },
        { "fcmp_oeq",        PIR_OP_FCMP_OEQ        },
        { "fcmp_one",        PIR_OP_FCMP_ONE        },
        { "fcmp_olt",        PIR_OP_FCMP_OLT        },
        { "fcmp_ole",        PIR_OP_FCMP_OLE        },
        { "fcmp_ogt",        PIR_OP_FCMP_OGT        },
        { "fcmp_oge",        PIR_OP_FCMP_OGE        },
        { "fcmp_ueq",        PIR_OP_FCMP_UEQ        },
        { "fcmp_une",        PIR_OP_FCMP_UNE        },
        { "fcmp_ult",        PIR_OP_FCMP_ULT        },
        { "fcmp_ule",        PIR_OP_FCMP_ULE        },
        { "fcmp_ugt",        PIR_OP_FCMP_UGT        },
        { "fcmp_uge",        PIR_OP_FCMP_UGE        },
        { "select",          PIR_OP_SELECT          },
        { "zext",            PIR_OP_ZEXT            },
        { "sext",            PIR_OP_SEXT            },
        { "trunc",           PIR_OP_TRUNC           },
        { "icvt_s",          PIR_OP_ICVT_S          },
        { "icvt_u",          PIR_OP_ICVT_U          },
        { "fptosi",          PIR_OP_FPTOSI          },
        { "fptoui",          PIR_OP_FPTOUI          },
        { "sitofp",          PIR_OP_SITOFP          },
        { "uitofp",          PIR_OP_UITOFP          },
        { "fpext",           PIR_OP_FPEXT           },
        { "fptrunc",         PIR_OP_FPTRUNC         },
        { "bitcast",         PIR_OP_BITCAST         },
        { "ptrtoint",        PIR_OP_PTRTOINT        },
        { "inttoptr",        PIR_OP_INTTOPTR        },
        { "addrspacecast",   PIR_OP_ADDRSPACECAST   },
        { "splat",           PIR_OP_SPLAT           },
        { "extract",         PIR_OP_EXTRACT         },
        { "insert",          PIR_OP_INSERT          },
        { "shuffle",         PIR_OP_SHUFFLE         },
        { "alloca",          PIR_OP_ALLOCA          },
        { "alloca_dyn",      PIR_OP_ALLOCA_DYN      },
        { "stacksave",       PIR_OP_STACKSAVE       },
        { "stackrestore",    PIR_OP_STACKRESTORE    },
        { "field_ptr",       PIR_OP_FIELD_PTR       },
        { "elem_ptr",        PIR_OP_ELEM_PTR        },
        { "ptr_add",         PIR_OP_PTR_ADD         },
        { "load",            PIR_OP_LOAD            },
        { "store",           PIR_OP_STORE           },
        { "memcpy",          PIR_OP_MEMCPY          },
        { "memmove",         PIR_OP_MEMMOVE         },
        { "memset",          PIR_OP_MEMSET          },
        { "atomic_load",     PIR_OP_ATOMIC_LOAD     },
        { "atomic_store",    PIR_OP_ATOMIC_STORE    },
        { "atomic_rmw",      PIR_OP_ATOMIC_RMW      },
        { "atomic_cmpxchg",  PIR_OP_ATOMIC_CMPXCHG  },
        { "fence",           PIR_OP_FENCE           },
        { "va_start",        PIR_OP_VA_START        },
        { "va_arg",          PIR_OP_VA_ARG          },
        { "va_arg_buf",      PIR_OP_VA_ARG_BUF      },
        { "va_copy",         PIR_OP_VA_COPY         },
        { "va_end",          PIR_OP_VA_END          },
        { "call",            PIR_OP_CALL            },
        { "call_indirect",   PIR_OP_CALL_INDIRECT   },
        { "trap_if",         PIR_OP_TRAP_IF         },
        { "jmp",             PIR_OP_JMP             },
        { "br",              PIR_OP_BR              },
        { "switch",          PIR_OP_SWITCH          },
        { "invoke",          PIR_OP_INVOKE          },
        { "invoke_indirect", PIR_OP_INVOKE_INDIRECT },
        { "resume",          PIR_OP_RESUME          },
        { "ret",             PIR_OP_RET             },
        { "tailcall",        PIR_OP_TAILCALL        },
        { "tailcall_indirect", PIR_OP_TAILCALL_INDIRECT },
        { "trap",            PIR_OP_TRAP            },
        { "unreachable",     PIR_OP_UNREACHABLE     }
    };
    for (size_t i = 0u; i < sizeof(tbl) / sizeof(tbl[0]); ++i) {
        if (strcmp(s, tbl[i].name) == 0) {
            *out = tbl[i].op;
            return true;
        }
    }
    return false;
}

static bool parse_mem_order(const char *s, PirMemOrder *out) {
    if (strcmp(s, "relaxed") == 0) { *out = PIR_ORDER_RELAXED; return true; }
    if (strcmp(s, "acquire") == 0) { *out = PIR_ORDER_ACQUIRE; return true; }
    if (strcmp(s, "release") == 0) { *out = PIR_ORDER_RELEASE; return true; }
    if (strcmp(s, "acq_rel") == 0) { *out = PIR_ORDER_ACQ_REL; return true; }
    if (strcmp(s, "seq_cst") == 0) { *out = PIR_ORDER_SEQ_CST; return true; }
    return false;
}

static bool parse_rmw_op(const char *s, PirRmwOp *out) {
    if (strcmp(s, "add")   == 0) { *out = PIR_RMW_ADD;   return true; }
    if (strcmp(s, "sub")   == 0) { *out = PIR_RMW_SUB;   return true; }
    if (strcmp(s, "and")   == 0) { *out = PIR_RMW_AND;   return true; }
    if (strcmp(s, "or")    == 0) { *out = PIR_RMW_OR;    return true; }
    if (strcmp(s, "xor")   == 0) { *out = PIR_RMW_XOR;   return true; }
    if (strcmp(s, "xchg")  == 0) { *out = PIR_RMW_XCHG;  return true; }
    if (strcmp(s, "nand")  == 0) { *out = PIR_RMW_NAND;  return true; }
    if (strcmp(s, "min_s") == 0) { *out = PIR_RMW_MIN_S; return true; }
    if (strcmp(s, "min_u") == 0) { *out = PIR_RMW_MIN_U; return true; }
    if (strcmp(s, "max_s") == 0) { *out = PIR_RMW_MAX_S; return true; }
    if (strcmp(s, "max_u") == 0) { *out = PIR_RMW_MAX_U; return true; }
    return false;
}

static bool parse_sem_flag(const char *s, uint32_t *out) {
    static const struct { const char *name; uint32_t bit; } tbl[] = {
        { "wrap",     PIR_FLAG_WRAP     },
        { "trap",     PIR_FLAG_TRAP     },
        { "trap_s",   PIR_FLAG_TRAP_S   },
        { "trap_u",   PIR_FLAG_TRAP_U   },
        { "unsafe",   PIR_FLAG_UNSAFE   },
        { "unsafe_s", PIR_FLAG_UNSAFE_S },
        { "unsafe_u", PIR_FLAG_UNSAFE_U },
        { "fast",     PIR_FLAG_FAST     },
        { "inbounds", PIR_FLAG_INBOUNDS },
        { "volatile", PIR_FLAG_VOLATILE },
        { "nounwind", PIR_FLAG_NOUNWIND },
        { "nonzero",  PIR_FLAG_NONZERO  }
    };
    for (size_t i = 0u; i < sizeof(tbl) / sizeof(tbl[0]); ++i) {
        if (strcmp(s, tbl[i].name) == 0) {
            *out = tbl[i].bit;
            return true;
        }
    }
    return false;
}

/* =========================================================================
 * Operands, Flags & Branch Targets
 * ========================================================================= */

static bool parse_flags_brackets(Parser *p, uint32_t *flags_out) {
    while (p->cur.kind == TOK_LBRACKET) {
        advance_tok(p);
        do {
            if (p->cur.kind != TOK_IDENT) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected flag identifier");
                return false;
            }
            uint32_t bit = 0u;
            if (!parse_sem_flag(p->cur.text, &bit)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown flag '%s'", p->cur.text);
                return false;
            }
            if ((*flags_out & bit) != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate flag '%s'", p->cur.text);
                return false;
            }
            *flags_out |= bit;
            advance_tok(p);
        } while (match_tok(p, TOK_COMMA));
        if (!expect_tok(p, TOK_RBRACKET, "']'")) {
            return false;
        }
    }
    return true;
}

static bool parse_align_clause(Parser *p, uint32_t *align_out) {
    if (!is_ident(p, "align")) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'align'");
        return false;
    }
    advance_tok(p);
    if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
        p->cur.int_lo == 0u || p->cur.int_lo > UINT32_MAX) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected non-zero integer alignment");
        return false;
    }
    *align_out = (uint32_t)p->cur.int_lo;
    advance_tok(p);
    return true;
}

static bool token_has_nul(const PirToken *t) {
    return t->len > 0u && memchr(t->text, '\0', t->len) != NULL;
}

static bool token_has_newline(const PirToken *t) {
    return t->len > 0u &&
           (memchr(t->text, '\n', t->len) != NULL || memchr(t->text, '\r', t->len) != NULL);
}

static bool parse_u64_positive(Parser *p, uint64_t *out, const char *what) {
    if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u || p->cur.int_lo == 0u) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected positive integer for %s", what);
        return false;
    }
    *out = p->cur.int_lo;
    advance_tok(p);
    return true;
}

static bool parse_u32_positive(Parser *p, uint32_t *out, const char *what) {
    uint64_t v = 0u;
    if (!parse_u64_positive(p, &v, what)) return false;
    if (v > UINT32_MAX) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "integer out of 32-bit range for %s", what);
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool parse_sym_offset(Parser *p, int64_t *out_off) {
    *out_off = 0;
    bool sub = false;
    if (p->cur.kind == TOK_PLUS || p->cur.kind == TOK_MINUS) {
        bool op_minus = (p->cur.kind == TOK_MINUS);
        advance_tok(p);
        if (p->cur.kind != TOK_INT || p->cur.int_hi != 0u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected integer symbol offset");
            return false;
        }
        if (op_minus && p->cur.int_neg) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "double-negated symbol offset is invalid");
            return false;
        }
        sub = op_minus || p->cur.int_neg;
    } else if (p->cur.kind == TOK_INT && p->cur.int_neg) {
        sub = true;
        if (p->cur.int_hi != 0u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "symbol offset out of signed 64-bit range");
            return false;
        }
    } else {
        return true;
    }
    uint64_t mag = p->cur.int_lo;
    if (sub ? (mag > (uint64_t)INT64_MAX + 1u) : (mag > (uint64_t)INT64_MAX)) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "symbol offset out of signed 64-bit range");
        return false;
    }
    *out_off = sub ? (int64_t)(UINT64_C(0) - mag) : (int64_t)mag;
    advance_tok(p);
    return true;
}

static bool parse_float_bits_after_scalar(Parser *p, PirScalarType sc,
                                          uint64_t *out_bits, uint32_t *out_f32_bits,
                                          double *out_raw) {
    /* Caller already matched `f16`/`f32`/`f64` followed by attached `:`. */
    advance_tok(p); /* consume ':' */
    if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col,
                       "expected unsigned integer bit pattern after '%s:'",
                       sc == PIR_SCALAR_F16 ? "f16" : (sc == PIR_SCALAR_F32 ? "f32" : "f64"));
        return false;
    }
    uint64_t raw = p->cur.int_lo;
    if (sc == PIR_SCALAR_F16) {
        if (raw > 0xFFFFu) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "f16 bit-pattern literal exceeds 16 bits");
            return false;
        }
        uint32_t b32 = pir_f16_to_f32_bits((uint16_t)raw);
        float fv = 0.0f;
        memcpy(&fv, &b32, sizeof(fv));
        *out_bits     = raw;
        *out_f32_bits = b32;
        *out_raw      = (double)fv;
    } else if (sc == PIR_SCALAR_F32) {
        if (raw > UINT32_MAX) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "f32 bit-pattern literal exceeds 32 bits");
            return false;
        }
        uint32_t b32 = (uint32_t)raw;
        float fv = 0.0f;
        memcpy(&fv, &b32, sizeof(fv));
        *out_bits     = (uint64_t)b32;
        *out_f32_bits = b32;
        *out_raw      = (double)fv;
    } else {
        double dv = 0.0;
        memcpy(&dv, &raw, sizeof(dv));
        float fv = (float)dv;
        uint32_t b32 = 0u;
        memcpy(&b32, &fv, sizeof(b32));
        *out_bits     = raw;
        *out_f32_bits = b32;
        *out_raw      = dv;
    }
    advance_tok(p);
    return true;
}

static bool parse_operand(Parser *p, PirFuncId func_idx, PirBlockId blk_idx,
                          PirInstId inst_idx, int which_target, uint32_t op_idx,
                          bool allow_invoke_kw, bool allow_type_tag,
                          bool allow_call_attrs, PirOperand *out) {
    memset(out, 0, sizeof(*out));
    out->type = pir_type_scalar(PIR_SCALAR_VOID);
    bool is_null_lit = false;

    if (p->cur.kind == TOK_LOCAL) {
        out->kind  = PIR_OPER_VAL;
        out->u.val = PIR_INVALID_ID;
        PendingValRef ref = { func_idx, blk_idx, inst_idx, which_target, op_idx,
                              p->cur.text, p->cur.line };
        PIR_VEC_PUSH(&p->pending_vals, ref);
        advance_tok(p);
    } else if (p->cur.kind == TOK_INT) {
        out->kind                  = PIR_OPER_IMM_INT;
        out->u.imm_int.lo          = p->cur.int_lo;
        out->u.imm_int.hi          = p->cur.int_hi;
        out->u.imm_int.is_negative = p->cur.int_neg;
        advance_tok(p);
    } else if (p->cur.kind == TOK_FLOAT) {
        uint32_t f32b = 0u;
        memcpy(&f32b, &p->cur.float_val_f32, sizeof(f32b));
        out->kind                     = PIR_OPER_IMM_FLOAT;
        out->u.imm_float.raw_val      = p->cur.float_val;
        out->u.imm_float.f32_bits     = f32b;
        out->u.imm_float.has_f32_bits = true;
        out->u.imm_float.f32_overflow = p->cur.float_f32_overflow;
        out->u.imm_float.bits         = encode_float_bits(p->cur.float_val, pir_type_scalar(PIR_SCALAR_F64));
        advance_tok(p);
    } else if (p->cur.kind == TOK_GLOBAL) {
        out->kind       = PIR_OPER_SYM;
        out->type       = pir_type_scalar(PIR_SCALAR_PTR);
        out->u.sym.name = p->cur.text;
        out->u.sym.id   = PIR_INVALID_ID;
        advance_tok(p);
        if (!parse_sym_offset(p, &out->u.sym.offset)) return false;
    } else if (is_ident(p, "null")) {
        out->kind   = PIR_OPER_IMM_INT;
        out->type   = pir_type_scalar(PIR_SCALAR_PTR);
        is_null_lit = true;
        advance_tok(p);
    } else if (is_ident(p, "f16") || is_ident(p, "f32") || is_ident(p, "f64")) {
        PirScalarType sc = (p->cur.text[1] == '1') ? PIR_SCALAR_F16
                         : (p->cur.text[1] == '3') ? PIR_SCALAR_F32 : PIR_SCALAR_F64;
        advance_tok(p);
        if (p->cur.kind != TOK_COLON || !p->cur.attached) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "expected ':<hex_bits>' in float bit-pattern literal");
            return false;
        }
        uint64_t fbits = 0u;
        uint32_t f32b  = 0u;
        double   fraw  = 0.0;
        if (!parse_float_bits_after_scalar(p, sc, &fbits, &f32b, &fraw)) return false;
        out->kind                     = PIR_OPER_IMM_FLOAT;
        out->type                     = pir_type_scalar(sc);
        out->has_explicit_type        = allow_type_tag;
        out->u.imm_float.bits         = fbits;
        out->u.imm_float.f32_bits     = f32b;
        out->u.imm_float.has_f32_bits = (sc == PIR_SCALAR_F32);
        out->u.imm_float.raw_val      = fraw;
    } else if (is_ident(p, "nan")) {
        double nv = (double)NAN;
        out->kind                = PIR_OPER_IMM_FLOAT;
        out->u.imm_float.raw_val = nv;
        out->u.imm_float.bits    = encode_float_bits(nv, pir_type_scalar(PIR_SCALAR_F64));
        advance_tok(p);
    } else if (is_ident(p, "inf")) {
        double iv = HUGE_VAL;
        out->kind                = PIR_OPER_IMM_FLOAT;
        out->u.imm_float.raw_val = iv;
        out->u.imm_float.bits    = encode_float_bits(iv, pir_type_scalar(PIR_SCALAR_F64));
        advance_tok(p);
    } else if (is_ident(p, "undef")) {
        out->kind = PIR_OPER_UNDEF;
        advance_tok(p);
        if (p->cur.kind == TOK_DOT_IDENT && p->cur.attached) {
            if (!parse_builtin_type_name(p->cur.text, &out->type)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "invalid undef type '.%s'", p->cur.text);
                return false;
            }
            out->has_explicit_type = true;
            advance_tok(p);
            if (!parse_opt_ptr_addrspace(p, &out->type)) return false;
        }
    } else if (allow_invoke_kw && is_ident(p, "ret")) {
        out->kind = PIR_OPER_INVOKE_RET;
        out->u.invoke_ret.index = 0u;
        out->u.invoke_ret.has_index = false;
        advance_tok(p);
        if (p->cur.kind == TOK_DOT_INT && p->cur.attached) {
            if (p->cur.int_lo > UINT32_MAX) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "invoke ret index out of range");
                return false;
            }
            out->u.invoke_ret.index = (uint32_t)p->cur.int_lo;
            out->u.invoke_ret.has_index = true;
            advance_tok(p);
        }
    } else if (allow_invoke_kw && is_ident(p, "exn")) {
        out->kind = PIR_OPER_INVOKE_EXN;
        out->type = pir_type_scalar(PIR_SCALAR_PTR);
        advance_tok(p);
    } else {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected operand");
        return false;
    }

    if (allow_type_tag && match_tok(p, TOK_COLON)) {
        if (out->has_explicit_type) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate explicit type annotation");
            return false;
        }
        out->has_explicit_type = true;
        if (is_ident(p, "byval")) {
            if (!allow_call_attrs) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "'byval' is only valid on call operands");
                return false;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_LPAREN, "'('")) return false;
            out->call_abi = PIR_PARAM_BYVAL;
            if (!parse_type(p, &out->call_abi_type)) return false;
            if (!expect_tok(p, TOK_RPAREN, "')'")) return false;
            out->type = pir_type_scalar(PIR_SCALAR_PTR);
        } else if (is_ident(p, "retbuf")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "'retbuf' is not valid on operands");
            return false;
        } else {
            if (!parse_type(p, &out->type)) return false;
            if (is_null_lit &&
                !(out->type.kind == PIR_TYPE_SCALAR && out->type.u.scalar == PIR_SCALAR_PTR)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "'null' explicit type annotation must be ptr or ptr(N)");
                return false;
            }
            if (out->kind == PIR_OPER_IMM_FLOAT) {
                float f32v = 0.0f;
                if (out->u.imm_float.has_f32_bits) {
                    memcpy(&f32v, &out->u.imm_float.f32_bits, sizeof(f32v));
                }
                out->u.imm_float.bits = encode_float_bits_tok(out->u.imm_float.raw_val, f32v,
                                                              out->u.imm_float.has_f32_bits, out->type);
            }
        }
        if (p->cur.kind == TOK_COLON) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate explicit type annotation");
            return false;
        }
    } else if (is_null_lit && allow_type_tag && !allow_call_attrs) {
        out->has_explicit_type = true;
    }
    if (allow_call_attrs) {
        while (p->cur.kind == TOK_IDENT) {
            if (strcmp(p->cur.text, "signext") == 0) {
                if ((out->call_attrs & PIR_PATTR_SIGNEXT) != 0u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'signext' attribute");
                    return false;
                }
                out->call_attrs |= PIR_PATTR_SIGNEXT;
                advance_tok(p);
            } else if (strcmp(p->cur.text, "zeroext") == 0) {
                if ((out->call_attrs & PIR_PATTR_ZEROEXT) != 0u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'zeroext' attribute");
                    return false;
                }
                out->call_attrs |= PIR_PATTR_ZEROEXT;
                advance_tok(p);
            } else if (strcmp(p->cur.text, "byval_size") == 0) {
                if (out->call_byval_size != 0u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'byval_size' attribute");
                    return false;
                }
                advance_tok(p);
                if (!parse_u64_positive(p, &out->call_byval_size, "byval_size")) return false;
            } else if (strcmp(p->cur.text, "byval_align") == 0) {
                if (out->call_byval_align != 0u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'byval_align' attribute");
                    return false;
                }
                advance_tok(p);
                if (!parse_u32_positive(p, &out->call_byval_align, "byval_align")) return false;
            } else if (strcmp(p->cur.text, "stack_align") == 0) {
                if (out->call_stack_align != 0u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'stack_align' attribute");
                    return false;
                }
                advance_tok(p);
                if (!parse_u32_positive(p, &out->call_stack_align, "stack_align")) return false;
            } else if (strcmp(p->cur.text, "force_stack") == 0) {
                if (out->call_force_stack) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'force_stack' attribute");
                    return false;
                }
                out->call_force_stack = true;
                advance_tok(p);
            } else if (strcmp(p->cur.text, "group_words") == 0) {
                if (out->call_group_words != 0u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'group_words' attribute");
                    return false;
                }
                advance_tok(p);
                uint32_t gw = 0u;
                if (!parse_u32_positive(p, &gw, "group_words")) return false;
                if (gw > 255u) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "group_words value %u exceeds 255", gw);
                    return false;
                }
                out->call_group_words = (uint8_t)gw;
            } else {
                break;
            }
        }
    }
    return true;
}

static bool parse_branch_target(Parser *p, PirFuncId func_idx, PirBlockId blk_idx,
                                PirInstId inst_idx, int which_target,
                                bool allow_invoke_kw, PirBranchTarget *out) {
    memset(out, 0, sizeof(*out));
    out->target = PIR_INVALID_ID;
    if (p->cur.kind != TOK_IDENT) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected block label");
        return false;
    }
    PendingTarget pt = { func_idx, inst_idx, which_target, p->cur.text, p->cur.line };
    PIR_VEC_PUSH(&p->pending_targets, pt);
    advance_tok(p);

    if (match_tok(p, TOK_LPAREN)) {
        PIR_VEC(PirOperand) args = {0};
        if (p->cur.kind != TOK_RPAREN) {
            do {
                PirOperand arg;
                if (!parse_operand(p, func_idx, blk_idx, inst_idx, which_target,
                                   args.len, allow_invoke_kw, false, false, &arg)) {
                    PIR_VEC_FREE(&args);
                    return false;
                }
                PIR_VEC_PUSH(&args, arg);
            } while (match_tok(p, TOK_COMMA));
        }
        if (!expect_tok(p, TOK_RPAREN, "')'")) {
            PIR_VEC_FREE(&args);
            return false;
        }
        if (args.len > 0u) {
            out->arg_count = args.len;
            out->args = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirOperand, args.len);
            memcpy(out->args, args.data, args.len * sizeof(PirOperand));
        }
        PIR_VEC_FREE(&args);
    }
    return true;
}

/* =========================================================================
 * Instruction Parsing
 * ========================================================================= */

static PirType infer_result0_type(PirOpcode op, PirType ty) {
    switch (op) {
        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            if (ty.kind == PIR_TYPE_VECTOR) {
                return pir_type_vec(pir_vec_mask_type(ty.u.vec));
            }
            return pir_type_scalar(PIR_SCALAR_I8);
        case PIR_OP_EXTRACT:
            if (ty.kind == PIR_TYPE_VECTOR) {
                return pir_type_scalar(pir_vec_elem_scalar(ty.u.vec));
            }
            return ty;
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST:
            return ty;
        case PIR_OP_ADDR:
        case PIR_OP_ALLOCA:
        case PIR_OP_ALLOCA_PTR:
        case PIR_OP_ALLOCA_DYN:
        case PIR_OP_STACKSAVE:
        case PIR_OP_FIELD_PTR:
        case PIR_OP_ELEM_PTR:
        case PIR_OP_PTR_ADD:
            return pir_type_scalar(PIR_SCALAR_PTR);
        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            return pir_type_scalar(PIR_SCALAR_VOID); /* Filled in module post-pass */
        case PIR_OP_CONST:
        case PIR_OP_COPY:
        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_ROTL: case PIR_OP_ROTR:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP: case PIR_OP_BITREV:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_SELECT:
        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: case PIR_OP_SITOFP: case PIR_OP_UITOFP:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT:
        case PIR_OP_SPLAT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_RMW: case PIR_OP_ATOMIC_CMPXCHG:
        case PIR_OP_VA_ARG:
            return ty;
        case PIR_OP_STACKRESTORE: case PIR_OP_STORE:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_ATOMIC_STORE: case PIR_OP_FENCE:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_JMP: case PIR_OP_BR: case PIR_OP_SWITCH:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
        case PIR_OP_RET: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_TRAP_IF:
        case PIR_OP_DBG_DECLARE: case PIR_OP_DBG_VALUE:
        case PIR_OP_TRAP: case PIR_OP_UNREACHABLE:
            return pir_type_scalar(PIR_SCALAR_VOID);
    }
    return pir_type_scalar(PIR_SCALAR_VOID);
}

static PirType infer_result1_type(PirOpcode op, PirType ty) {
    if (op == PIR_OP_MUL_WIDE_U || op == PIR_OP_MUL_WIDE_S) {
        return ty;
    }
    return pir_type_scalar(PIR_SCALAR_I8);
}

static PirValueId define_value(Parser *p, PirFunction *fn, const char *name, PirType ty,
                               PirBlockId def_block, PirInstId def_inst,
                               uint32_t param_idx, uint32_t line) {
    /* Duplicate check (O(1) amortized via per-function hash table):
     * - Duplicate function param -> error
     * - Duplicate within same block (param or inst) -> error
     * - Instruction result colliding with any func param or other inst result -> error
     * - Block param in block B sharing a name with block param in block A (A != B) is allowed
     *   (matches PIR.md Example 2 and roundtrip/03_block_args_loop.pir). */
    bool is_blk_param = (def_block != PIR_INVALID_ID && def_inst == PIR_INVALID_ID);
    if (fn->values.len >= p->val_ht_next_cap) {
        uint32_t ncap = p->val_ht_next_cap ? p->val_ht_next_cap * 2u : 64u;
        while (ncap <= fn->values.len) ncap *= 2u;
        uint32_t *nn = (uint32_t *)realloc(p->val_ht_next, (size_t)ncap * sizeof(uint32_t));
        if (!nn) abort();
        p->val_ht_next     = nn;
        p->val_ht_next_cap = ncap;
    }
    if (fn->values.len * 2u >= p->val_ht_cap && p->val_ht_cap < (1u << 24)) {
        uint32_t ncap = p->val_ht_cap ? p->val_ht_cap * 2u : 64u;
        while (ncap <= fn->values.len * 2u && ncap < (1u << 24)) ncap *= 2u;
        uint32_t *nh = (uint32_t *)malloc((size_t)ncap * sizeof(uint32_t));
        if (!nh) abort();
        for (uint32_t i = 0u; i < ncap; ++i) nh[i] = PIR_INVALID_ID;
        uint32_t mask = ncap - 1u;
        for (uint32_t i = 0u; i < fn->values.len; ++i) {
            uint32_t bkt = pir_fnv1a_str(fn->values.data[i].name) & mask;
            p->val_ht_next[i] = nh[bkt];
            nh[bkt] = i;
        }
        free(p->val_ht_head);
        p->val_ht_head = nh;
        p->val_ht_cap  = ncap;
    }
    uint32_t bkt = pir_fnv1a_str(name) & (p->val_ht_cap - 1u);
    for (uint32_t i = p->val_ht_head[bkt]; i != PIR_INVALID_ID; i = p->val_ht_next[i]) {
        const PirValueDef *v = &fn->values.data[i];
        if (strcmp(v->name, name) != 0) continue;
        bool other_blk_param = (v->def_block != PIR_INVALID_ID && v->def_inst == PIR_INVALID_ID);
        if (is_blk_param && other_blk_param && v->def_block != def_block) {
            continue;
        }
        pir_diag_error(p->diag, line, 0u, "SSA value '%%%s' defined more than once", name);
        break;
    }
    PirValueDef vd;
    vd.name        = name;
    vd.type        = ty;
    vd.def_block   = def_block;
    vd.def_inst    = def_inst;
    vd.param_index = param_idx;
    PirValueId id  = fn->values.len;
    PIR_VEC_PUSH(&fn->values, vd);
    p->val_ht_next[id] = p->val_ht_head[bkt];
    p->val_ht_head[bkt] = id;
    return id;
}

static void assign_literal_type(PirOperand *op, PirType ty) {
    if (op->has_explicit_type) {
        return;
    }
    if (op->kind == PIR_OPER_IMM_INT) {
        if (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) {
            op->type = ty;
        } else if (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_PTR &&
                   op->type.addrspace == 0u && ty.kind == PIR_TYPE_SCALAR &&
                   ty.u.scalar == PIR_SCALAR_PTR) {
            op->type.addrspace = ty.addrspace;
        }
    } else if (op->kind == PIR_OPER_IMM_FLOAT) {
        if (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) {
            op->type = ty;
            float f32v = 0.0f;
            if (op->u.imm_float.has_f32_bits) {
                memcpy(&f32v, &op->u.imm_float.f32_bits, sizeof(f32v));
            }
            op->u.imm_float.bits = encode_float_bits_tok(op->u.imm_float.raw_val, f32v,
                                                         op->u.imm_float.has_f32_bits, op->type);
        }
    } else if (op->kind == PIR_OPER_UNDEF) {
        if (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) {
            op->type = ty;
        }
    }
}

typedef PIR_VEC(PirOperand) PirOperandVec;

static bool parse_call_args(Parser *p, PirFuncId func_idx, PirBlockId blk_idx,
                            PirInstId inst_idx, PirOperandVec *ops) {
    if (!expect_tok(p, TOK_LPAREN, "'('")) return false;
    if (p->cur.kind != TOK_RPAREN) {
        do {
            PirOperand arg;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, ops->len,
                               false, true, true, &arg)) {
                return false;
            }
            PIR_VEC_PUSH(ops, arg);
        } while (match_tok(p, TOK_COMMA));
    }
    return expect_tok(p, TOK_RPAREN, "')'");
}

static bool parse_dbg_stmt(Parser *p, PirFuncId func_idx, PirBlockId blk_idx,
                           uint32_t current_loc_idx, PirOpcode op) {
    PirFunction *fn = &p->mod->funcs.data[func_idx];
    uint32_t line = p->cur.line;
    advance_tok(p); /* consume .dbg_declare or .dbg_value */

    PirInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op                = op;
    inst.ty                = pir_type_scalar(PIR_SCALAR_VOID);
    inst.aux_type          = pir_type_scalar(PIR_SCALAR_VOID);
    inst.results[0]        = PIR_INVALID_ID;
    inst.results[1]        = PIR_INVALID_ID;
    inst.sig_id            = PIR_INVALID_ID;
    inst.targets[0].target = PIR_INVALID_ID;
    inst.targets[1].target = PIR_INVALID_ID;
    inst.dbg_var           = PIR_INVALID_ID;
    inst.loc_idx           = current_loc_idx;
    inst.src_line          = line;

    PirInstId inst_idx = fn->insts.len;
    if (!parse_dbg_ref(p, &inst.dbg_var)) return false;
    if (!expect_tok(p, TOK_COMMA, "','")) return false;

    PirOperand val;
    if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false,
                       op == PIR_OP_DBG_VALUE, false, &val)) {
        return false;
    }
    if (op == PIR_OP_DBG_DECLARE) {
        assign_literal_type(&val, pir_type_scalar(PIR_SCALAR_PTR));
    } else if (val.kind == PIR_OPER_UNDEF) {
        if (val.type.kind == PIR_TYPE_SCALAR && val.type.u.scalar == PIR_SCALAR_VOID) {
            assign_literal_type(&val, pir_type_scalar(PIR_SCALAR_I8));
        }
    } else if (val.kind == PIR_OPER_IMM_INT) {
        if (val.type.kind == PIR_TYPE_SCALAR && val.type.u.scalar == PIR_SCALAR_VOID) {
            assign_literal_type(&val, pir_type_scalar(PIR_SCALAR_I64));
        }
    } else if (val.kind == PIR_OPER_IMM_FLOAT) {
        if (val.type.kind == PIR_TYPE_SCALAR && val.type.u.scalar == PIR_SCALAR_VOID) {
            assign_literal_type(&val, pir_type_scalar(PIR_SCALAR_F64));
        }
    }

    PIR_VEC(PirDbgExprOp) exprs = { NULL, 0u, 0u };
    while (match_tok(p, TOK_COMMA)) {
        PirDbgExprOp eo;
        memset(&eo, 0, sizeof(eo));
        if (is_ident(p, "deref")) {
            eo.kind = PIR_DBG_EXPR_DEREF;
            advance_tok(p);
        } else if (is_ident(p, "plus_const")) {
            eo.kind = PIR_DBG_EXPR_PLUS_CONST;
            advance_tok(p);
            if (p->cur.kind != TOK_INT || p->cur.int_hi != 0u) {
                PIR_VEC_FREE(&exprs);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected integer offset after plus_const");
                return false;
            }
            uint64_t mag = p->cur.int_lo;
            if (p->cur.int_neg ? (mag > (uint64_t)INT64_MAX + 1u) : (mag > (uint64_t)INT64_MAX)) {
                PIR_VEC_FREE(&exprs);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "plus_const offset out of signed 64-bit range");
                return false;
            }
            eo.imm = p->cur.int_neg ? (int64_t)(UINT64_C(0) - mag) : (int64_t)mag;
            advance_tok(p);
        } else if (is_ident(p, "piece")) {
            eo.kind = PIR_DBG_EXPR_PIECE;
            advance_tok(p);
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                p->cur.int_lo > (uint64_t)INT64_MAX) {
                PIR_VEC_FREE(&exprs);
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "expected byte offset in 0..INT64_MAX in piece");
                return false;
            }
            eo.imm = (int64_t)p->cur.int_lo;
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) { PIR_VEC_FREE(&exprs); return false; }
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u || p->cur.int_lo > UINT32_MAX) {
                PIR_VEC_FREE(&exprs);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected bit width in piece");
                return false;
            }
            eo.bits = (uint32_t)p->cur.int_lo;
            advance_tok(p);
        } else {
            PIR_VEC_FREE(&exprs);
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "expected debug expression op (deref, plus_const, piece)");
            return false;
        }
        PIR_VEC_PUSH(&exprs, eo);
    }

    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        PIR_VEC_FREE(&exprs);
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "unexpected trailing token on debug binding");
        return false;
    }

    inst.operand_count = 1u;
    inst.operands = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirOperand, 1u);
    inst.operands[0] = val;
    if (exprs.len > 0u) {
        inst.dbg_expr_count = exprs.len;
        inst.dbg_expr = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirDbgExprOp, exprs.len);
        memcpy(inst.dbg_expr, exprs.data, exprs.len * sizeof(PirDbgExprOp));
    }
    PIR_VEC_FREE(&exprs);

    PIR_VEC_PUSH(&fn->insts, inst);
    PIR_VEC_PUSH(&fn->blocks.data[blk_idx].insts, inst_idx);
    return true;
}

static bool parse_instruction(Parser *p, PirFuncId func_idx, PirBlockId blk_idx,
                              uint32_t current_loc_idx) {
    PirFunction *fn = &p->mod->funcs.data[func_idx];
    uint32_t line = p->cur.line;
    PIR_VEC(const char *) res_names = {0};

    if (p->cur.kind == TOK_LOCAL) {
        PIR_VEC_PUSH(&res_names, p->cur.text);
        advance_tok(p);
        while (match_tok(p, TOK_COMMA)) {
            if (p->cur.kind != TOK_LOCAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected result register after ','");
                PIR_VEC_FREE(&res_names);
                return false;
            }
            PIR_VEC_PUSH(&res_names, p->cur.text);
            advance_tok(p);
        }
        if (!expect_tok(p, TOK_EQ, "'='")) {
            PIR_VEC_FREE(&res_names);
            return false;
        }
    }

    if (p->cur.kind != TOK_IDENT) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected opcode");
        PIR_VEC_FREE(&res_names);
        return false;
    }
    const char *op_name = p->cur.text;
    uint32_t op_col = p->cur.col;
    PirOpcode op = PIR_OP_CONST;
    if (!parse_opcode_name(op_name, &op)) {
        pir_diag_error(p->diag, line, op_col, "unknown opcode '%s'", op_name);
        PIR_VEC_FREE(&res_names);
        return false;
    }
    advance_tok(p);

    PirInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op          = op;
    inst.ty          = pir_type_scalar(PIR_SCALAR_VOID);
    inst.aux_type    = pir_type_scalar(PIR_SCALAR_VOID);
    inst.results[0]  = PIR_INVALID_ID;
    inst.results[1]  = PIR_INVALID_ID;
    inst.sig_id      = PIR_INVALID_ID;
    inst.targets[0].target = PIR_INVALID_ID;
    inst.targets[1].target = PIR_INVALID_ID;
    inst.dbg_var           = PIR_INVALID_ID;
    inst.loc_idx     = current_loc_idx;
    inst.src_line    = line;

    /* Handle attached suffixes: `.op` for atomic_rmw, `.ptr` for alloca.ptr, `.type` otherwise. */
    if (op == PIR_OP_ATOMIC_RMW) {
        if (p->cur.kind != TOK_DOT_IDENT || !p->cur.attached ||
            !parse_rmw_op(p->cur.text, &inst.rmw_op)) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "expected atomic_rmw sub-op (.add/.sub/.and/.or/.xor/.xchg/.nand/.min_s/.min_u/.max_s/.max_u)");
            PIR_VEC_FREE(&res_names);
            return false;
        }
        advance_tok(p);
    }
    bool had_type_suffix = false;
    if (op == PIR_OP_ALLOCA && p->cur.kind == TOK_DOT_IDENT && p->cur.attached &&
        strcmp(p->cur.text, "ptr") == 0) {
        inst.op = PIR_OP_ALLOCA_PTR;
        inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
        advance_tok(p);
    } else if (p->cur.kind == TOK_DOT_IDENT && p->cur.attached) {
        if (!parse_builtin_type_name(p->cur.text, &inst.ty)) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "invalid opcode type suffix '.%s'", p->cur.text);
            PIR_VEC_FREE(&res_names);
            return false;
        }
        had_type_suffix = true;
        advance_tok(p);
        if (!parse_opt_ptr_addrspace(p, &inst.ty)) {
            PIR_VEC_FREE(&res_names);
            return false;
        }
    }
    if (had_type_suffix) {
        bool forbids_suffix = false;
        switch (inst.op) {
            case PIR_OP_FENCE:
            case PIR_OP_JMP:
            case PIR_OP_BR:
            case PIR_OP_TRAP:
            case PIR_OP_UNREACHABLE:
            case PIR_OP_RESUME:
            case PIR_OP_RET:
            case PIR_OP_ADDR:
            case PIR_OP_ALLOCA:
            case PIR_OP_ALLOCA_DYN:
            case PIR_OP_STACKSAVE:
            case PIR_OP_STACKRESTORE:
            case PIR_OP_FIELD_PTR:
            case PIR_OP_ELEM_PTR:
            case PIR_OP_MEMCPY:
            case PIR_OP_MEMMOVE:
            case PIR_OP_MEMSET:
            case PIR_OP_VA_START:
            case PIR_OP_VA_ARG_BUF:
            case PIR_OP_VA_COPY:
            case PIR_OP_VA_END:
                forbids_suffix = true;
                break;
            case PIR_OP_CONST:
            case PIR_OP_COPY:
            case PIR_OP_ADD:
            case PIR_OP_SUB:
            case PIR_OP_MUL:
            case PIR_OP_DIV_S:
            case PIR_OP_DIV_U:
            case PIR_OP_REM_S:
            case PIR_OP_REM_U:
            case PIR_OP_NEG:
            case PIR_OP_NOT:
            case PIR_OP_ABS:
            case PIR_OP_MIN_S:
            case PIR_OP_MIN_U:
            case PIR_OP_MAX_S:
            case PIR_OP_MAX_U:
            case PIR_OP_ADD_SAT_S:
            case PIR_OP_ADD_SAT_U:
            case PIR_OP_SUB_SAT_S:
            case PIR_OP_SUB_SAT_U:
            case PIR_OP_AND:
            case PIR_OP_OR:
            case PIR_OP_XOR:
            case PIR_OP_SHL:
            case PIR_OP_SHR:
            case PIR_OP_SAR:
            case PIR_OP_ROTL:
            case PIR_OP_ROTR:
            case PIR_OP_ADD_OVF_S:
            case PIR_OP_ADD_OVF_U:
            case PIR_OP_SUB_OVF_S:
            case PIR_OP_SUB_OVF_U:
            case PIR_OP_MUL_OVF_S:
            case PIR_OP_MUL_OVF_U:
            case PIR_OP_ADD_CARRY:
            case PIR_OP_SUB_BORROW:
            case PIR_OP_MUL_WIDE_S:
            case PIR_OP_MUL_WIDE_U:
            case PIR_OP_CLZ:
            case PIR_OP_CTZ:
            case PIR_OP_POPCNT:
            case PIR_OP_BSWAP:
            case PIR_OP_BITREV:
            case PIR_OP_FADD:
            case PIR_OP_FSUB:
            case PIR_OP_FMUL:
            case PIR_OP_FDIV:
            case PIR_OP_FNEG:
            case PIR_OP_FABS:
            case PIR_OP_FMIN:
            case PIR_OP_FMAX:
            case PIR_OP_FSQRT:
            case PIR_OP_FMA:
            case PIR_OP_FLOOR:
            case PIR_OP_CEIL:
            case PIR_OP_FTRUNC:
            case PIR_OP_ROUND:
            case PIR_OP_CMP_EQ:
            case PIR_OP_CMP_NE:
            case PIR_OP_CMP_LT_S:
            case PIR_OP_CMP_LE_S:
            case PIR_OP_CMP_GT_S:
            case PIR_OP_CMP_GE_S:
            case PIR_OP_CMP_LT_U:
            case PIR_OP_CMP_LE_U:
            case PIR_OP_CMP_GT_U:
            case PIR_OP_CMP_GE_U:
            case PIR_OP_FCMP_OEQ:
            case PIR_OP_FCMP_ONE:
            case PIR_OP_FCMP_OLT:
            case PIR_OP_FCMP_OLE:
            case PIR_OP_FCMP_OGT:
            case PIR_OP_FCMP_OGE:
            case PIR_OP_FCMP_UEQ:
            case PIR_OP_FCMP_UNE:
            case PIR_OP_FCMP_ULT:
            case PIR_OP_FCMP_ULE:
            case PIR_OP_FCMP_UGT:
            case PIR_OP_FCMP_UGE:
            case PIR_OP_TRUNC:
            case PIR_OP_SEXT:
            case PIR_OP_ZEXT:
            case PIR_OP_ICVT_S:
            case PIR_OP_ICVT_U:
            case PIR_OP_FPTRUNC:
            case PIR_OP_FPEXT:
            case PIR_OP_SITOFP:
            case PIR_OP_UITOFP:
            case PIR_OP_FPTOSI:
            case PIR_OP_FPTOUI:
            case PIR_OP_PTRTOINT:
            case PIR_OP_INTTOPTR:
            case PIR_OP_ADDRSPACECAST:
            case PIR_OP_BITCAST:
            case PIR_OP_SPLAT:
            case PIR_OP_EXTRACT:
            case PIR_OP_INSERT:
            case PIR_OP_SHUFFLE:
            case PIR_OP_SELECT:
            case PIR_OP_ALLOCA_PTR:
            case PIR_OP_PTR_ADD:
            case PIR_OP_LOAD:
            case PIR_OP_STORE:
            case PIR_OP_ATOMIC_LOAD:
            case PIR_OP_ATOMIC_STORE:
            case PIR_OP_ATOMIC_RMW:
            case PIR_OP_ATOMIC_CMPXCHG:
            case PIR_OP_VA_ARG:
            case PIR_OP_SWITCH:
                break;
            case PIR_OP_CALL:
            case PIR_OP_CALL_INDIRECT:
            case PIR_OP_INVOKE:
            case PIR_OP_INVOKE_INDIRECT:
            case PIR_OP_TAILCALL:
            case PIR_OP_TAILCALL_INDIRECT:
            case PIR_OP_TRAP_IF:
            case PIR_OP_DBG_DECLARE:
            case PIR_OP_DBG_VALUE:
                forbids_suffix = true;
                break;
        }
        if (forbids_suffix) {
            pir_diag_error(p->diag, line, 0u, "opcode does not take a type suffix");
            PIR_VEC_FREE(&res_names);
            return false;
        }
    }

    PirInstId inst_idx = fn->insts.len;
    PirOperandVec ops = {0};

    switch (inst.op) {
        case PIR_OP_ALLOCA: {
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            if (!parse_type(p, &inst.aux_type)) goto fail;
            if (match_tok(p, TOK_COMMA)) {
                if (!parse_align_clause(p, &inst.align)) goto fail;
            }
            break;
        }
        case PIR_OP_ALLOCA_PTR: {
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected byte count for alloca.ptr");
                goto fail;
            }
            inst.imm_u64 = p->cur.int_lo;
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_align_clause(p, &inst.align)) goto fail;
            break;
        }
        case PIR_OP_ALLOCA_DYN: {
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            PirOperand sz;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, true, false, &sz)) goto fail;
            assign_literal_type(&sz, default_ptr_int_type(p->mod));
            PIR_VEC_PUSH(&ops, sz);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_align_clause(p, &inst.align)) goto fail;
            break;
        }
        case PIR_OP_STACKSAVE:
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            break;
        case PIR_OP_STACKRESTORE: {
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            PirOperand sp;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &sp)) goto fail;
            assign_literal_type(&sp, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, sp);
            break;
        }
        case PIR_OP_FIELD_PTR: {
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            if (!parse_type(p, &inst.aux_type)) goto fail;
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            PirOperand base;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &base)) goto fail;
            assign_literal_type(&base, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, base);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected constant field index");
                goto fail;
            }
            inst.imm_u64 = p->cur.int_lo;
            advance_tok(p);
            break;
        }
        case PIR_OP_ELEM_PTR: {
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            if (!parse_type(p, &inst.aux_type)) goto fail;
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            PirOperand base, idx;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &base)) goto fail;
            assign_literal_type(&base, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, base);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &idx)) goto fail;
            assign_literal_type(&idx, pir_type_scalar(PIR_SCALAR_I64));
            PIR_VEC_PUSH(&ops, idx);
            break;
        }
        case PIR_OP_LOAD: {
            PirOperand ptr;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &ptr)) goto fail;
            assign_literal_type(&ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ptr);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_align_clause(p, &inst.align)) goto fail;
            if (!parse_flags_brackets(p, &inst.flags)) goto fail;
            break;
        }
        case PIR_OP_STORE: {
            PirOperand val, ptr;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &val)) goto fail;
            assign_literal_type(&val, inst.ty);
            PIR_VEC_PUSH(&ops, val);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &ptr)) goto fail;
            assign_literal_type(&ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ptr);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_align_clause(p, &inst.align)) goto fail;
            if (!parse_flags_brackets(p, &inst.flags)) goto fail;
            break;
        }
        case PIR_OP_MEMCPY:
        case PIR_OP_MEMMOVE:
        case PIR_OP_MEMSET: {
            PirOperand a0, a1, a2;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &a0)) goto fail;
            assign_literal_type(&a0, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, a0);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &a1)) goto fail;
            assign_literal_type(&a1, inst.op == PIR_OP_MEMSET
                                     ? pir_type_scalar(PIR_SCALAR_I8)
                                     : pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, a1);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 2u, false, false, false, &a2)) goto fail;
            assign_literal_type(&a2, pir_type_scalar(PIR_SCALAR_I64));
            PIR_VEC_PUSH(&ops, a2);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_align_clause(p, &inst.align)) goto fail;
            if (!parse_flags_brackets(p, &inst.flags)) goto fail;
            break;
        }
        case PIR_OP_ATOMIC_LOAD: {
            PirOperand ptr;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &ptr)) goto fail;
            assign_literal_type(&ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ptr);
            if (!expect_tok(p, TOK_LBRACKET, "'['")) goto fail;
            if (p->cur.kind != TOK_IDENT || !parse_mem_order(p->cur.text, &inst.order)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected memory ordering");
                goto fail;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_RBRACKET, "']'")) goto fail;
            break;
        }
        case PIR_OP_ATOMIC_STORE: {
            PirOperand val, ptr;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &val)) goto fail;
            assign_literal_type(&val, inst.ty);
            PIR_VEC_PUSH(&ops, val);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &ptr)) goto fail;
            assign_literal_type(&ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ptr);
            if (!expect_tok(p, TOK_LBRACKET, "'['")) goto fail;
            if (p->cur.kind != TOK_IDENT || !parse_mem_order(p->cur.text, &inst.order)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected memory ordering");
                goto fail;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_RBRACKET, "']'")) goto fail;
            break;
        }
        case PIR_OP_ATOMIC_RMW: {
            PirOperand ptr, val;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &ptr)) goto fail;
            assign_literal_type(&ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ptr);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &val)) goto fail;
            assign_literal_type(&val, inst.ty);
            PIR_VEC_PUSH(&ops, val);
            if (!expect_tok(p, TOK_LBRACKET, "'['")) goto fail;
            if (p->cur.kind != TOK_IDENT || !parse_mem_order(p->cur.text, &inst.order)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected memory ordering");
                goto fail;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_RBRACKET, "']'")) goto fail;
            break;
        }
        case PIR_OP_ATOMIC_CMPXCHG: {
            PirOperand ptr, exp_v, new_v;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &ptr)) goto fail;
            assign_literal_type(&ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ptr);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &exp_v)) goto fail;
            assign_literal_type(&exp_v, inst.ty);
            PIR_VEC_PUSH(&ops, exp_v);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 2u, false, false, false, &new_v)) goto fail;
            assign_literal_type(&new_v, inst.ty);
            PIR_VEC_PUSH(&ops, new_v);
            if (!expect_tok(p, TOK_LBRACKET, "'['")) goto fail;
            if (p->cur.kind != TOK_IDENT || !parse_mem_order(p->cur.text, &inst.order)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected success memory ordering");
                goto fail;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (p->cur.kind != TOK_IDENT || !parse_mem_order(p->cur.text, &inst.fail_order)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected failure memory ordering");
                goto fail;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_RBRACKET, "']'")) goto fail;
            break;
        }
        case PIR_OP_FENCE: {
            if (!expect_tok(p, TOK_LBRACKET, "'['")) goto fail;
            if (p->cur.kind != TOK_IDENT || !parse_mem_order(p->cur.text, &inst.order)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected fence memory ordering");
                goto fail;
            }
            advance_tok(p);
            if (!expect_tok(p, TOK_RBRACKET, "']'")) goto fail;
            break;
        }
        case PIR_OP_VA_ARG_BUF: {
            if (!parse_type(p, &inst.aux_type)) goto fail;
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            PirOperand dst, ap;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &dst)) goto fail;
            assign_literal_type(&dst, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, dst);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &ap)) goto fail;
            assign_literal_type(&ap, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, ap);
            break;
        }
        case PIR_OP_EXTRACT: {
            PirOperand vec;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &vec)) goto fail;
            assign_literal_type(&vec, inst.ty);
            PIR_VEC_PUSH(&ops, vec);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected lane index");
                goto fail;
            }
            inst.imm_u64 = p->cur.int_lo;
            advance_tok(p);
            break;
        }
        case PIR_OP_INSERT: {
            PirOperand vec, sc;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &vec)) goto fail;
            assign_literal_type(&vec, inst.ty);
            PIR_VEC_PUSH(&ops, vec);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &sc)) goto fail;
            if (inst.ty.kind == PIR_TYPE_VECTOR) {
                assign_literal_type(&sc, pir_type_scalar(pir_vec_elem_scalar(inst.ty.u.vec)));
            }
            PIR_VEC_PUSH(&ops, sc);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected lane index");
                goto fail;
            }
            inst.imm_u64 = p->cur.int_lo;
            advance_tok(p);
            break;
        }
        case PIR_OP_SHUFFLE: {
            PirOperand v1, v2;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &v1)) goto fail;
            assign_literal_type(&v1, inst.ty);
            PIR_VEC_PUSH(&ops, v1);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 1u, false, false, false, &v2)) goto fail;
            assign_literal_type(&v2, inst.ty);
            PIR_VEC_PUSH(&ops, v2);
            if (!expect_tok(p, TOK_LBRACKET, "'['")) goto fail;
            PIR_VEC(uint8_t) mask = {0};
            do {
                if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                    p->cur.int_lo > 255u) {
                    PIR_VEC_FREE(&mask);
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected shuffle lane index");
                    goto fail;
                }
                PIR_VEC_PUSH(&mask, (uint8_t)p->cur.int_lo);
                advance_tok(p);
            } while (match_tok(p, TOK_COMMA));
            if (!expect_tok(p, TOK_RBRACKET, "']'")) {
                PIR_VEC_FREE(&mask);
                goto fail;
            }
            inst.shuffle_len  = mask.len;
            inst.shuffle_mask = PIR_ARENA_NEW_ARRAY(&p->mod->arena, uint8_t, mask.len);
            memcpy(inst.shuffle_mask, mask.data, mask.len);
            PIR_VEC_FREE(&mask);
            break;
        }
        case PIR_OP_CALL:
        case PIR_OP_TAILCALL: {
            PirOperand callee;
            if (p->cur.kind != TOK_GLOBAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected callee @symbol");
                goto fail;
            }
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &callee)) goto fail;
            PIR_VEC_PUSH(&ops, callee);
            if (match_tok(p, TOK_COLON)) {
                if (p->cur.kind != TOK_GLOBAL) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected signature @Sig after ':'");
                    goto fail;
                }
                PendingSigRef sr = { func_idx, inst_idx, p->cur.text, p->cur.line };
                PIR_VEC_PUSH(&p->pending_sigs, sr);
                advance_tok(p);
            }
            if (!parse_call_args(p, func_idx, blk_idx, inst_idx, &ops)) goto fail;
            if (!parse_flags_brackets(p, &inst.flags)) goto fail;
            break;
        }
        case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TAILCALL_INDIRECT: {
            if (p->cur.kind != TOK_GLOBAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected signature @Sig");
                goto fail;
            }
            PendingSigRef sr = { func_idx, inst_idx, p->cur.text, p->cur.line };
            PIR_VEC_PUSH(&p->pending_sigs, sr);
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            PirOperand fn_ptr;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &fn_ptr)) goto fail;
            assign_literal_type(&fn_ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, fn_ptr);
            if (!parse_call_args(p, func_idx, blk_idx, inst_idx, &ops)) goto fail;
            if (!parse_flags_brackets(p, &inst.flags)) goto fail;
            break;
        }
        case PIR_OP_TRAP_IF: {
            PirOperand cond;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &cond)) goto fail;
            assign_literal_type(&cond, pir_type_scalar(PIR_SCALAR_I8));
            PIR_VEC_PUSH(&ops, cond);
            break;
        }
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;
        case PIR_OP_INVOKE: {
            PirOperand callee;
            if (p->cur.kind != TOK_GLOBAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected callee @symbol");
                goto fail;
            }
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &callee)) goto fail;
            PIR_VEC_PUSH(&ops, callee);
            if (match_tok(p, TOK_COLON)) {
                if (p->cur.kind != TOK_GLOBAL) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected signature @Sig after ':'");
                    goto fail;
                }
                PendingSigRef sr = { func_idx, inst_idx, p->cur.text, p->cur.line };
                PIR_VEC_PUSH(&p->pending_sigs, sr);
                advance_tok(p);
            }
            if (!parse_call_args(p, func_idx, blk_idx, inst_idx, &ops)) goto fail;
            if (!expect_tok(p, TOK_COMMA, "',' before 'then'")) goto fail;
            if (!is_ident(p, "then")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'then' in invoke");
                goto fail;
            }
            advance_tok(p);
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 0, true, &inst.targets[0])) goto fail;
            if (!expect_tok(p, TOK_COMMA, "',' before 'unwind'")) goto fail;
            if (!is_ident(p, "unwind")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'unwind' in invoke");
                goto fail;
            }
            advance_tok(p);
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 1, true, &inst.targets[1])) goto fail;
            break;
        }
        case PIR_OP_INVOKE_INDIRECT: {
            if (p->cur.kind != TOK_GLOBAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected signature @Sig");
                goto fail;
            }
            PendingSigRef sr = { func_idx, inst_idx, p->cur.text, p->cur.line };
            PIR_VEC_PUSH(&p->pending_sigs, sr);
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            PirOperand fn_ptr;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &fn_ptr)) goto fail;
            assign_literal_type(&fn_ptr, pir_type_scalar(PIR_SCALAR_PTR));
            PIR_VEC_PUSH(&ops, fn_ptr);
            if (!parse_call_args(p, func_idx, blk_idx, inst_idx, &ops)) goto fail;
            if (!expect_tok(p, TOK_COMMA, "',' before 'then'")) goto fail;
            if (!is_ident(p, "then")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'then' in invoke_indirect");
                goto fail;
            }
            advance_tok(p);
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 0, true, &inst.targets[0])) goto fail;
            if (!expect_tok(p, TOK_COMMA, "',' before 'unwind'")) goto fail;
            if (!is_ident(p, "unwind")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'unwind' in invoke_indirect");
                goto fail;
            }
            advance_tok(p);
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 1, true, &inst.targets[1])) goto fail;
            break;
        }
        case PIR_OP_JMP: {
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 0, false, &inst.targets[0])) goto fail;
            break;
        }
        case PIR_OP_BR: {
            PirOperand cond;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &cond)) goto fail;
            assign_literal_type(&cond, pir_type_scalar(PIR_SCALAR_I8));
            PIR_VEC_PUSH(&ops, cond);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 0, false, &inst.targets[0])) goto fail;
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 1, false, &inst.targets[1])) goto fail;
            break;
        }
        case PIR_OP_SWITCH: {
            PirOperand val;
            if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, 0u, false, false, false, &val)) goto fail;
            assign_literal_type(&val, inst.ty);
            PIR_VEC_PUSH(&ops, val);
            if (!expect_tok(p, TOK_COMMA, "','")) goto fail;
            if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, 0, false, &inst.targets[0])) goto fail;
            if (!expect_tok(p, TOK_NEWLINE, "newline after switch header")) goto fail;
            skip_newlines(p);
            PIR_VEC(PirSwitchCase) cases = {0};
            while (!is_directive(p, "endswitch") && p->cur.kind != TOK_EOF) {
                PirSwitchCase sc;
                memset(&sc, 0, sizeof(sc));
                if (is_directive(p, "case")) {
                    advance_tok(p);
                    if (p->cur.kind != TOK_INT) {
                        PIR_VEC_FREE(&cases);
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected integer after '.case'");
                        goto fail;
                    }
                    sc.lo_lo           = p->cur.int_lo;
                    sc.lo_hi           = p->cur.int_hi;
                    sc.lo_neg          = p->cur.int_neg;
                    sc.is_range        = false;
                    sc.is_signed_range = false;
                    advance_tok(p);
                } else if (is_directive(p, "range_s") || is_directive(p, "range_u")) {
                    bool is_signed = (strcmp(p->cur.text, "range_s") == 0);
                    advance_tok(p);
                    if (p->cur.kind != TOK_INT) {
                        PIR_VEC_FREE(&cases);
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected lower bound integer in switch range");
                        goto fail;
                    }
                    sc.lo_lo  = p->cur.int_lo;
                    sc.lo_hi  = p->cur.int_hi;
                    sc.lo_neg = p->cur.int_neg;
                    advance_tok(p);
                    if (!expect_tok(p, TOK_COMMA, "','")) { PIR_VEC_FREE(&cases); goto fail; }
                    if (p->cur.kind != TOK_INT) {
                        PIR_VEC_FREE(&cases);
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected upper bound integer in switch range");
                        goto fail;
                    }
                    sc.hi_lo           = p->cur.int_lo;
                    sc.hi_hi           = p->cur.int_hi;
                    sc.hi_neg          = p->cur.int_neg;
                    sc.is_range        = true;
                    sc.is_signed_range = is_signed;
                    advance_tok(p);
                } else {
                    PIR_VEC_FREE(&cases);
                    pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                   "expected '.case', '.range_s', '.range_u', or '.endswitch' in switch");
                    goto fail;
                }
                if (!expect_tok(p, TOK_COMMA, "','")) { PIR_VEC_FREE(&cases); goto fail; }
                int which = 2 + (int)cases.len;
                if (!parse_branch_target(p, func_idx, blk_idx, inst_idx, which, false, &sc.target)) {
                    PIR_VEC_FREE(&cases);
                    goto fail;
                }
                PIR_VEC_PUSH(&cases, sc);
                if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                    PIR_VEC_FREE(&cases);
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after switch case");
                    goto fail;
                }
                skip_newlines(p);
            }
            if (!is_directive(p, "endswitch")) {
                PIR_VEC_FREE(&cases);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.endswitch'");
                goto fail;
            }
            advance_tok(p);
            if (cases.len > 0u) {
                inst.switch_case_count = cases.len;
                inst.switch_cases = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirSwitchCase, cases.len);
                memcpy(inst.switch_cases, cases.data, cases.len * sizeof(PirSwitchCase));
            }
            PIR_VEC_FREE(&cases);
            break;
        }
        case PIR_OP_RET: {
            inst.ty = fn->ret_type;
            if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                uint32_t ri = 0u;
                do {
                    PirOperand rv;
                    if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, ri, false, false, false, &rv)) goto fail;
                    PirType exp_ty = (ri < pir_fn_ret_count(fn)) ? pir_fn_ret_type(fn, ri) : fn->ret_type;
                    assign_literal_type(&rv, exp_ty);
                    PIR_VEC_PUSH(&ops, rv);
                    ri++;
                } while (match_tok(p, TOK_COMMA));
            }
            break;
        }
        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            break;
        case PIR_OP_ADDR:
            inst.ty = pir_type_scalar(PIR_SCALAR_PTR);
            /* fallthrough */
        case PIR_OP_CONST:
        case PIR_OP_COPY:
        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_ROTL: case PIR_OP_ROTR:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP: case PIR_OP_BITREV:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_SELECT:
        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: case PIR_OP_SITOFP: case PIR_OP_UITOFP:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: case PIR_OP_ADDRSPACECAST:
        case PIR_OP_SPLAT:
        case PIR_OP_PTR_ADD:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_RESUME: {
            bool is_cast_op = pir_op_is_cast(inst.op);
            if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_LBRACKET &&
                p->cur.kind != TOK_EOF) {
                do {
                    PirOperand o;
                    if (!parse_operand(p, func_idx, blk_idx, inst_idx, -1, ops.len,
                                       false, is_cast_op, false, &o)) {
                        goto fail;
                    }
                    PIR_VEC_PUSH(&ops, o);
                } while (match_tok(p, TOK_COMMA));
            }
            if (!parse_flags_brackets(p, &inst.flags)) goto fail;

            /* Assign inferred literal types for standard ops. */
            for (uint32_t k = 0u; k < ops.len; ++k) {
                PirType expected = inst.ty;
                if (inst.op == PIR_OP_SPLAT && inst.ty.kind == PIR_TYPE_VECTOR) {
                    expected = pir_type_scalar(pir_vec_elem_scalar(inst.ty.u.vec));
                } else if ((inst.op == PIR_OP_ADD_CARRY || inst.op == PIR_OP_SUB_BORROW) && k == 2u) {
                    expected = pir_type_scalar(PIR_SCALAR_I8);
                } else if (inst.op == PIR_OP_SELECT && k == 0u) {
                    expected = (inst.ty.kind == PIR_TYPE_VECTOR)
                               ? pir_type_vec(pir_vec_mask_type(inst.ty.u.vec))
                               : pir_type_scalar(PIR_SCALAR_I8);
                } else if (inst.op == PIR_OP_PTR_ADD && k == 0u) {
                    expected = pir_type_scalar(PIR_SCALAR_PTR);
                } else if (inst.op == PIR_OP_VA_START || inst.op == PIR_OP_VA_ARG ||
                           inst.op == PIR_OP_VA_COPY || inst.op == PIR_OP_VA_END ||
                           inst.op == PIR_OP_RESUME || inst.op == PIR_OP_PTRTOINT ||
                           inst.op == PIR_OP_ADDRSPACECAST) {
                    expected = pir_type_scalar(PIR_SCALAR_PTR);
                } else if (inst.op == PIR_OP_ICVT_S || inst.op == PIR_OP_ICVT_U) {
                    expected = pir_type_scalar(PIR_SCALAR_VOID);
                } else if (inst.op == PIR_OP_INTTOPTR) {
                    expected = default_ptr_int_type(p->mod);
                } else if (inst.op == PIR_OP_SITOFP || inst.op == PIR_OP_UITOFP) {
                    expected = pir_type_scalar(PIR_SCALAR_I64);
                } else if (inst.op == PIR_OP_FPTOSI || inst.op == PIR_OP_FPTOUI ||
                           inst.op == PIR_OP_FPTRUNC) {
                    expected = pir_type_scalar(PIR_SCALAR_F64);
                } else if (inst.op == PIR_OP_FPEXT) {
                    expected = pir_type_scalar(PIR_SCALAR_F32);
                } else if (inst.op == PIR_OP_BITCAST && ops.data[k].kind == PIR_OPER_IMM_FLOAT &&
                           inst.ty.kind == PIR_TYPE_SCALAR) {
                    if (inst.ty.u.scalar == PIR_SCALAR_I16) {
                        expected = pir_type_scalar(PIR_SCALAR_F16);
                    } else if (inst.ty.u.scalar == PIR_SCALAR_I32) {
                        expected = pir_type_scalar(PIR_SCALAR_F32);
                    } else if (inst.ty.u.scalar == PIR_SCALAR_I64) {
                        expected = pir_type_scalar(PIR_SCALAR_F64);
                    }
                } else if (inst.op == PIR_OP_BITCAST && ops.data[k].kind == PIR_OPER_IMM_INT &&
                           inst.ty.kind == PIR_TYPE_SCALAR) {
                    if (inst.ty.u.scalar == PIR_SCALAR_F16) {
                        expected = pir_type_scalar(PIR_SCALAR_I16);
                    } else if (inst.ty.u.scalar == PIR_SCALAR_F32) {
                        expected = pir_type_scalar(PIR_SCALAR_I32);
                    } else if (inst.ty.u.scalar == PIR_SCALAR_F64) {
                        expected = pir_type_scalar(PIR_SCALAR_I64);
                    }
                }
                assign_literal_type(&ops.data[k], expected);
            }
            break;
        }
    }

    if (ops.len > 0u) {
        inst.operand_count = ops.len;
        inst.operands = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirOperand, ops.len);
        memcpy(inst.operands, ops.data, ops.len * sizeof(PirOperand));
    }
    PIR_VEC_FREE(&ops);

    if (res_names.len > 0u) {
        if (res_names.len > 2u) {
            pir_inst_alloc_results(p->mod, &inst, res_names.len);
        }
        for (uint32_t r = 0u; r < res_names.len; ++r) {
            PirType rty = (r == 0u) ? infer_result0_type(inst.op, inst.ty)
                        : (r == 1u) ? infer_result1_type(inst.op, inst.ty)
                                    : pir_type_scalar(PIR_SCALAR_VOID);
            PirValueId vid = define_value(p, fn, res_names.data[r], rty,
                                          blk_idx, inst_idx, r, line);
            pir_inst_set_result(&inst, r, vid);
        }
    }
    PIR_VEC_FREE(&res_names);

    PIR_VEC_PUSH(&fn->insts, inst);
    PIR_VEC_PUSH(&fn->blocks.data[blk_idx].insts, inst_idx);

    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "unexpected trailing token on instruction");
        return false;
    }
    return true;

fail:
    PIR_VEC_FREE(&res_names);
    PIR_VEC_FREE(&ops);
    return false;
}

/* =========================================================================
 * Declarations: type, sig, global/data/tls, func
 * ========================================================================= */

static bool parse_param_list(Parser *p, bool require_names,
                             PirParamDecl **out_params, uint32_t *out_count,
                             bool *out_variadic) {
    *out_params   = NULL;
    *out_count    = 0u;
    *out_variadic = false;
    if (!expect_tok(p, TOK_LPAREN, "'('")) return false;
    PIR_VEC(PirParamDecl) params = {0};

    if (p->cur.kind != TOK_RPAREN) {
        do {
            if (match_tok(p, TOK_ELLIPSIS)) {
                *out_variadic = true;
                break;
            }
            PirParamDecl pd;
            memset(&pd, 0, sizeof(pd));
            pd.val_id   = PIR_INVALID_ID;
            pd.abi_type = pir_type_scalar(PIR_SCALAR_VOID);

            if (p->cur.kind == TOK_LOCAL) {
                pd.name = p->cur.text;
                advance_tok(p);
                if (!expect_tok(p, TOK_COLON, "':'")) { PIR_VEC_FREE(&params); return false; }
            } else if (require_names) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected parameter name '%%name'");
                PIR_VEC_FREE(&params);
                return false;
            }

            if (is_ident(p, "byval")) {
                advance_tok(p);
                if (!expect_tok(p, TOK_LPAREN, "'('")) { PIR_VEC_FREE(&params); return false; }
                pd.abi_kind = PIR_PARAM_BYVAL;
                pd.type     = pir_type_scalar(PIR_SCALAR_PTR);
                if (!parse_type(p, &pd.abi_type)) { PIR_VEC_FREE(&params); return false; }
                if (!expect_tok(p, TOK_RPAREN, "')'")) { PIR_VEC_FREE(&params); return false; }
            } else if (is_ident(p, "retbuf")) {
                advance_tok(p);
                if (!expect_tok(p, TOK_LPAREN, "'('")) { PIR_VEC_FREE(&params); return false; }
                pd.abi_kind = PIR_PARAM_RETBUF;
                pd.type     = pir_type_scalar(PIR_SCALAR_PTR);
                if (!parse_type(p, &pd.abi_type)) { PIR_VEC_FREE(&params); return false; }
                if (!expect_tok(p, TOK_RPAREN, "')'")) { PIR_VEC_FREE(&params); return false; }
            } else {
                if (!parse_type(p, &pd.type)) { PIR_VEC_FREE(&params); return false; }
            }

            while (p->cur.kind == TOK_IDENT) {
                if (strcmp(p->cur.text, "noalias") == 0) {
                    if ((pd.attrs & PIR_PATTR_NOALIAS) != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'noalias' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    pd.attrs |= PIR_PATTR_NOALIAS;
                    advance_tok(p);
                } else if (strcmp(p->cur.text, "signext") == 0) {
                    if ((pd.attrs & PIR_PATTR_SIGNEXT) != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'signext' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    pd.attrs |= PIR_PATTR_SIGNEXT;
                    advance_tok(p);
                } else if (strcmp(p->cur.text, "zeroext") == 0) {
                    if ((pd.attrs & PIR_PATTR_ZEROEXT) != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'zeroext' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    pd.attrs |= PIR_PATTR_ZEROEXT;
                    advance_tok(p);
                } else if (strcmp(p->cur.text, "byval_size") == 0) {
                    if (pd.abi_byval_size != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'byval_size' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    advance_tok(p);
                    if (!parse_u64_positive(p, &pd.abi_byval_size, "byval_size")) {
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                } else if (strcmp(p->cur.text, "byval_align") == 0) {
                    if (pd.abi_byval_align != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'byval_align' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    advance_tok(p);
                    if (!parse_u32_positive(p, &pd.abi_byval_align, "byval_align")) {
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                } else if (strcmp(p->cur.text, "stack_align") == 0) {
                    if (pd.abi_stack_align != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'stack_align' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    advance_tok(p);
                    if (!parse_u32_positive(p, &pd.abi_stack_align, "stack_align")) {
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                } else if (strcmp(p->cur.text, "force_stack") == 0) {
                    if (pd.abi_force_stack) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'force_stack' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    pd.abi_force_stack = true;
                    advance_tok(p);
                } else if (strcmp(p->cur.text, "group_words") == 0) {
                    if (pd.abi_group_words != 0u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'group_words' attribute");
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    advance_tok(p);
                    uint32_t gw = 0u;
                    if (!parse_u32_positive(p, &gw, "group_words")) {
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    if (gw > 255u) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "group_words value %u exceeds 255", gw);
                        PIR_VEC_FREE(&params);
                        return false;
                    }
                    pd.abi_group_words = (uint8_t)gw;
                } else {
                    break;
                }
            }
            PIR_VEC_PUSH(&params, pd);
        } while (match_tok(p, TOK_COMMA));
    }

    if (!expect_tok(p, TOK_RPAREN, "')'")) {
        PIR_VEC_FREE(&params);
        return false;
    }
    if (params.len > 0u) {
        *out_count  = params.len;
        *out_params = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirParamDecl, params.len);
        memcpy(*out_params, params.data, params.len * sizeof(PirParamDecl));
    }
    PIR_VEC_FREE(&params);
    return true;
}

static void parse_opt_linkage(Parser *p, PirLinkage *linkage_out, bool *is_weak_extern_out) {
    *linkage_out        = PIR_LINK_INTERNAL;
    *is_weak_extern_out = false;
    if (is_ident(p, "export")) {
        *linkage_out = PIR_LINK_EXPORT;
        advance_tok(p);
    } else if (is_ident(p, "hidden")) {
        *linkage_out = PIR_LINK_HIDDEN;
        advance_tok(p);
    } else if (is_ident(p, "weak")) {
        *linkage_out = PIR_LINK_WEAK;
        advance_tok(p);
        if (is_ident(p, "extern")) {
            *linkage_out        = PIR_LINK_EXTERN;
            *is_weak_extern_out = true;
            advance_tok(p);
        }
    } else if (is_ident(p, "extern")) {
        *linkage_out = PIR_LINK_EXTERN;
        advance_tok(p);
    }
}

static bool parse_fn_cc_and_attrs(Parser *p, PirCallingConv *cc_out,
                                  uint32_t *attrs_out, const char **sec_out,
                                  PirCabiRetInfo *cabi_ret_out, PirDbgId *dbg_out) {
    *cc_out    = PIR_CC_INTERNAL;
    *attrs_out = PIR_FATTR_NONE;
    if (sec_out) *sec_out = NULL;
    if (cabi_ret_out) memset(cabi_ret_out, 0, sizeof(*cabi_ret_out));
    if (dbg_out) *dbg_out = PIR_INVALID_ID;

    bool saw_cc = false;
    while (match_tok(p, TOK_COMMA)) {
        if (dbg_out && p->cur.kind == TOK_META && p->cur.text && strcmp(p->cur.text, "dbg") == 0) {
            if (*dbg_out != PIR_INVALID_ID) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate '!dbg' attachment");
                return false;
            }
            advance_tok(p);
            if (!parse_dbg_ref(p, dbg_out)) return false;
        } else if (is_ident(p, "cc")) {
            if (saw_cc) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'cc' clause");
                return false;
            }
            saw_cc = true;
            advance_tok(p);
            if (p->cur.kind != TOK_STRING || token_has_nul(&p->cur)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected calling convention string");
                return false;
            }
            if (strcmp(p->cur.text, "c") == 0) {
                *cc_out = PIR_CC_C;
            } else if (strcmp(p->cur.text, "internal") == 0) {
                *cc_out = PIR_CC_INTERNAL;
            } else {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown calling convention '%s'", p->cur.text);
                return false;
            }
            advance_tok(p);
        } else if (is_ident(p, "section") && sec_out) {
            if (*sec_out != NULL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'section' clause");
                return false;
            }
            advance_tok(p);
            if (p->cur.kind != TOK_STRING || token_has_nul(&p->cur) || token_has_newline(&p->cur)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected valid section name string");
                return false;
            }
            *sec_out = p->cur.text;
            advance_tok(p);
        } else {
            static const struct { const char *name; uint32_t bit; } FN_ATTR_TBL[] = {
                { "nounwind",      PIR_FATTR_NOUNWIND      },
                { "noreturn",      PIR_FATTR_NORETURN      },
                { "readonly",      PIR_FATTR_READONLY      },
                { "signext",       PIR_FATTR_RET_SIGNEXT   },
                { "zeroext",       PIR_FATTR_RET_ZEROEXT   },
                { "inline",        PIR_FATTR_INLINE        },
                { "noinline",      PIR_FATTR_NOINLINE      },
                { "naked",         PIR_FATTR_NAKED         },
                { "returns_twice", PIR_FATTR_RETURNS_TWICE }
            };
            uint32_t matched_bit = 0u;
            for (size_t ai = 0u; ai < sizeof(FN_ATTR_TBL) / sizeof(FN_ATTR_TBL[0]); ++ai) {
                if (is_ident(p, FN_ATTR_TBL[ai].name)) {
                    matched_bit = FN_ATTR_TBL[ai].bit;
                    break;
                }
            }
            if (matched_bit != 0u) {
                if (*attrs_out & matched_bit) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                   "duplicate procedure attribute '%s'", p->cur.text);
                    return false;
                }
                *attrs_out |= matched_bit;
                advance_tok(p);
            } else if (cabi_ret_out && is_ident(p, "sret_x8")) {
                if (cabi_ret_out->kind != PIR_CABI_RET_NONE) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate or conflicting return ABI attribute");
                    return false;
                }
                cabi_ret_out->kind = PIR_CABI_RET_SRET_X8;
                advance_tok(p);
            } else if (cabi_ret_out && is_ident(p, "sret_rax")) {
                if (cabi_ret_out->kind != PIR_CABI_RET_NONE) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate or conflicting return ABI attribute");
                    return false;
                }
                cabi_ret_out->kind = PIR_CABI_RET_SRET_RAX;
                advance_tok(p);
            } else {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "expected procedure attribute after ','");
                return false;
            }
        }
    }
    return true;
}

static bool parse_type_opts(Parser *p, uint32_t *min_align_out, bool *abi_memory_out) {
    while (match_tok(p, TOK_COMMA)) {
        if (is_ident(p, "align")) {
            if (*min_align_out != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "duplicate 'align' in .type declaration");
                return false;
            }
            advance_tok(p);
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                p->cur.int_lo == 0u || (p->cur.int_lo & (p->cur.int_lo - 1u)) != 0u ||
                p->cur.int_lo > 4096u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "expected power-of-two alignment in .type declaration");
                return false;
            }
            *min_align_out = (uint32_t)p->cur.int_lo;
            advance_tok(p);
        } else if (is_ident(p, "memory")) {
            if (*abi_memory_out) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "duplicate 'memory' in .type declaration");
                return false;
            }
            *abi_memory_out = true;
            advance_tok(p);
        } else {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "expected 'align' or 'memory' after ',' in .type declaration");
            return false;
        }
    }
    return true;
}

static bool parse_type_decl(Parser *p) {
    uint32_t line = p->cur.line;
    advance_tok(p); /* consume '.type' */
    if (p->cur.kind != TOK_GLOBAL) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected @Type name");
        return false;
    }
    const char *name = p->cur.text;
    advance_tok(p);
    if (!expect_tok(p, TOK_COMMA, "','")) return false;

    PirTypeId id = intern_named_agg(p, name, line);
    if (is_agg_defined(p, id)) {
        pir_diag_error(p->diag, line, 0u, "duplicate type definition '@%s'", name);
        return false;
    }

    uint32_t min_align = 0u;
    bool abi_memory = false;

    if (is_ident(p, "array")) {
        advance_tok(p);
        if (!expect_tok(p, TOK_COMMA, "','")) return false;
        if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected array length");
            return false;
        }
        uint64_t alen = p->cur.int_lo;
        advance_tok(p);
        if (!expect_tok(p, TOK_COMMA, "','")) return false;
        PirType elem;
        if (!parse_type(p, &elem)) return false;
        if (!parse_type_opts(p, &min_align, &abi_memory)) return false;
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .type array declaration");
            return false;
        }
        PirAggDef *def  = &p->mod->agg_types.data[id];
        def->src_line   = line;
        def->kind       = PIR_AGG_ARRAY;
        def->elem_type  = elem;
        def->array_len  = alen;
        def->min_align  = min_align;
        def->abi_memory = abi_memory;
    } else if (is_ident(p, "layout")) {
        advance_tok(p);
        if (!expect_tok(p, TOK_COMMA, "','")) return false;
        if (!is_ident(p, "size")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'size' in .type layout");
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected unsigned byte size in .type layout");
            return false;
        }
        uint64_t lsize = p->cur.int_lo;
        advance_tok(p);
        if (!expect_tok(p, TOK_COMMA, "','")) return false;
        if (!is_ident(p, "align")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'align' in .type layout");
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
            p->cur.int_lo == 0u || (p->cur.int_lo & (p->cur.int_lo - 1u)) != 0u ||
            p->cur.int_lo > 4096u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected power-of-two alignment in .type layout");
            return false;
        }
        min_align = (uint32_t)p->cur.int_lo;
        advance_tok(p);
        if (match_tok(p, TOK_COMMA)) {
            if (!is_ident(p, "memory")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'memory' after ',' in .type layout");
                return false;
            }
            abi_memory = true;
            advance_tok(p);
        }
        if (!expect_tok(p, TOK_NEWLINE, "newline after .type layout header")) return false;
        skip_newlines(p);
        PIR_VEC(PirType)  fields  = {0};
        PIR_VEC(uint64_t) offsets = {0};
        while (!is_directive(p, "endtype") && p->cur.kind != TOK_EOF) {
            if (!is_directive(p, "at")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "expected '.at' or '.endtype' in layout declaration");
                PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
                return false;
            }
            advance_tok(p);
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "expected unsigned byte offset after '.at'");
                PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
                return false;
            }
            uint64_t foff = p->cur.int_lo;
            advance_tok(p);
            if (!expect_tok(p, TOK_COMMA, "','")) {
                PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
                return false;
            }
            PirType ft;
            if (!parse_type(p, &ft)) {
                PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
                return false;
            }
            PIR_VEC_PUSH(&fields, ft);
            PIR_VEC_PUSH(&offsets, foff);
            if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .at field");
                PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
                return false;
            }
            skip_newlines(p);
        }
        if (!is_directive(p, "endtype")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.endtype'");
            PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .endtype");
            PIR_VEC_FREE(&fields); PIR_VEC_FREE(&offsets);
            return false;
        }
        PirAggDef *def     = &p->mod->agg_types.data[id];
        def->src_line      = line;
        def->kind          = PIR_AGG_LAYOUT;
        def->explicit_size = lsize;
        def->min_align     = min_align;
        def->abi_memory    = abi_memory;
        def->field_count   = fields.len;
        if (fields.len > 0u) {
            def->fields        = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirType, fields.len);
            def->field_offsets = PIR_ARENA_NEW_ARRAY(&p->mod->arena, uint64_t, fields.len);
            memcpy(def->fields, fields.data, fields.len * sizeof(PirType));
            memcpy(def->field_offsets, offsets.data, fields.len * sizeof(uint64_t));
        }
        PIR_VEC_FREE(&fields);
        PIR_VEC_FREE(&offsets);
    } else if (is_ident(p, "struct") || is_ident(p, "packed") || is_ident(p, "union")) {
        PirAggKind kind = is_ident(p, "packed") ? PIR_AGG_PACKED_STRUCT
                        : is_ident(p, "union")  ? PIR_AGG_UNION
                                                : PIR_AGG_STRUCT;
        advance_tok(p);
        if (!parse_type_opts(p, &min_align, &abi_memory)) return false;
        if (!expect_tok(p, TOK_NEWLINE, "newline after .type header")) return false;
        skip_newlines(p);
        PIR_VEC(PirType) fields = {0};
        while (!is_directive(p, "endtype") && p->cur.kind != TOK_EOF) {
            if (!is_directive(p, "field")) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "expected '.field' or '.endtype' in type declaration");
                PIR_VEC_FREE(&fields);
                return false;
            }
            advance_tok(p);
            PirType ft;
            if (!parse_type(p, &ft)) { PIR_VEC_FREE(&fields); return false; }
            PIR_VEC_PUSH(&fields, ft);
            if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .field");
                PIR_VEC_FREE(&fields);
                return false;
            }
            skip_newlines(p);
        }
        if (!is_directive(p, "endtype")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.endtype'");
            PIR_VEC_FREE(&fields);
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .endtype");
            PIR_VEC_FREE(&fields);
            return false;
        }
        PirAggDef *def  = &p->mod->agg_types.data[id];
        def->src_line   = line;
        def->kind       = kind;
        def->min_align  = min_align;
        def->abi_memory = abi_memory;
        def->field_count = fields.len;
        if (fields.len > 0u) {
            def->fields = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirType, fields.len);
            memcpy(def->fields, fields.data, fields.len * sizeof(PirType));
        }
        PIR_VEC_FREE(&fields);
    } else {
        pir_diag_error(p->diag, p->cur.line, p->cur.col,
                       "expected 'struct', 'packed', 'union', 'layout', or 'array' in .type");
        return false;
    }

    mark_agg_defined(p, id);
    return true;
}

static bool parse_ret_type_list(Parser *p, PirType *ret_type_out,
                                PirType **ret_types_out, uint32_t *ret_count_out) {
    *ret_types_out = NULL;
    *ret_count_out = 0u;
    if (match_tok(p, TOK_LPAREN)) {
        PIR_VEC(PirType) rts = {0};
        if (p->cur.kind != TOK_RPAREN) {
            do {
                PirType t;
                if (!parse_type(p, &t)) { PIR_VEC_FREE(&rts); return false; }
                PIR_VEC_PUSH(&rts, t);
            } while (match_tok(p, TOK_COMMA));
        }
        if (!expect_tok(p, TOK_RPAREN, "')'")) { PIR_VEC_FREE(&rts); return false; }
        if (rts.len < 2u) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "multi-value return tuple requires at least 2 types (use ': void' or ': T')");
            PIR_VEC_FREE(&rts);
            return false;
        }
        pir_set_ret_types(p->mod, ret_type_out, ret_types_out, ret_count_out, rts.data, rts.len);
        PIR_VEC_FREE(&rts);
        return true;
    }
    if (!parse_type(p, ret_type_out)) return false;
    *ret_count_out = pir_type_is_void(*ret_type_out) ? 0u : 1u;
    return true;
}

static bool parse_sig_decl(Parser *p) {
    uint32_t line = p->cur.line;
    advance_tok(p); /* consume '.sig' */
    if (p->cur.kind != TOK_GLOBAL) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected @Sig name");
        return false;
    }
    PirSigDef sig;
    memset(&sig, 0, sizeof(sig));
    sig.name     = p->cur.text;
    sig.src_line = line;
    advance_tok(p);
    if (!parse_param_list(p, false, &sig.params, &sig.param_count, &sig.is_variadic)) return false;
    if (!expect_tok(p, TOK_COLON, "':'")) return false;
    if (!parse_ret_type_list(p, &sig.ret_type, &sig.ret_types, &sig.ret_count)) return false;
    if (!parse_fn_cc_and_attrs(p, &sig.cc, &sig.attrs, NULL, &sig.cabi_ret, NULL)) return false;
    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .sig declaration");
        return false;
    }
    PIR_VEC_PUSH(&p->mod->sigs, sig);
    return true;
}

typedef PIR_VEC(PirGlobalItem) PirGlobalItemVec;

static bool parse_data_float_elem(Parser *p, PirScalarType sc, PirGlobalItem *out) {
    memset(out, 0, sizeof(*out));
    if (is_ident(p, "f16") || is_ident(p, "f32") || is_ident(p, "f64")) {
        PirScalarType psc = (p->cur.text[1] == '1') ? PIR_SCALAR_F16
                          : (p->cur.text[1] == '3') ? PIR_SCALAR_F32 : PIR_SCALAR_F64;
        if (psc != sc) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "float bit-pattern prefix '%s:' mismatches data directive", p->cur.text);
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_COLON || !p->cur.attached) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "expected ':<hex_bits>' in float bit-pattern literal");
            return false;
        }
        uint64_t fbits = 0u;
        uint32_t f32b  = 0u;
        double   fraw  = 0.0;
        if (!parse_float_bits_after_scalar(p, sc, &fbits, &f32b, &fraw)) return false;
        out->kind         = PIR_GITEM_FLOAT;
        out->item_scalar  = sc;
        out->float_bits   = fbits;
        out->float32_bits = f32b;
        out->has_f32_bits = (sc == PIR_SCALAR_F32);
        return true;
    }
    if (p->cur.kind == TOK_FLOAT || is_ident(p, "nan") || is_ident(p, "inf")) {
        double v = 0.0;
        float vf = 0.0f;
        bool has_f32 = false;
        bool f32_ovf = false;
        if (p->cur.kind == TOK_FLOAT) {
            v       = p->cur.float_val;
            vf      = p->cur.float_val_f32;
            has_f32 = true;
            f32_ovf = p->cur.float_f32_overflow;
        } else if (strcmp(p->cur.text, "nan") == 0) {
            v       = (double)NAN;
            vf      = (float)NAN;
            has_f32 = true;
        } else {
            v       = HUGE_VAL;
            vf      = HUGE_VALF;
            has_f32 = true;
        }
        uint32_t f32b = 0u;
        memcpy(&f32b, &vf, sizeof(f32b));
        out->kind         = PIR_GITEM_FLOAT;
        out->item_scalar  = sc;
        out->float32_bits = f32b;
        out->has_f32_bits = has_f32;
        out->f32_overflow = f32_ovf;
        out->float_bits   = encode_float_bits_tok(v, vf, has_f32, pir_type_scalar(sc));
        advance_tok(p);
        return true;
    }
    if (p->cur.kind == TOK_INT) {
        out->kind        = PIR_GITEM_INT;
        out->item_scalar = sc;
        out->int_lo      = p->cur.int_lo;
        out->int_hi      = p->cur.int_hi;
        out->int_neg     = p->cur.int_neg;
        advance_tok(p);
        return true;
    }
    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected floating-point literal in data item");
    return false;
}

static bool parse_data_item_line(Parser *p, PirGlobalItemVec *items) {
    if (p->cur.kind != TOK_DOT_IDENT || p->cur.attached || !p->cur.text) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected data item directive or '.enddata'");
        return false;
    }
    const char *dir = p->cur.text;
    advance_tok(p);

    if (strcmp(dir, "bytes") == 0) {
        uint32_t start = items->len;
        bool has_str = false;
        uint64_t total_len = 0u;
        do {
            PirGlobalItem it;
            memset(&it, 0, sizeof(it));
            if (p->cur.kind == TOK_STRING) {
                it.kind  = PIR_GITEM_BYTES;
                it.bytes = (const uint8_t *)p->cur.text;
                it.len   = (uint64_t)p->cur.len;
                has_str  = true;
                total_len += it.len;
                advance_tok(p);
            } else if (p->cur.kind == TOK_INT) {
                if (p->cur.int_hi != 0u ||
                    (p->cur.int_neg ? p->cur.int_lo > 128u : p->cur.int_lo > 255u)) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                   ".bytes integer literal out of [-128, 255] range");
                    return false;
                }
                it.kind        = PIR_GITEM_INT;
                it.item_scalar = PIR_SCALAR_I8;
                it.int_lo      = p->cur.int_lo;
                it.int_hi      = p->cur.int_hi;
                it.int_neg     = p->cur.int_neg;
                total_len += 1u;
                advance_tok(p);
            } else {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected string or byte integer in .bytes");
                return false;
            }
            PIR_VEC_PUSH(items, it);
        } while (match_tok(p, TOK_COMMA));
        if (has_str && items->len > start + 1u) {
            uint8_t *buf = (total_len > 0u)
                           ? PIR_ARENA_NEW_ARRAY(&p->mod->arena, uint8_t, total_len)
                           : PIR_ARENA_NEW_ARRAY(&p->mod->arena, uint8_t, 1u);
            uint64_t pos = 0u;
            for (uint32_t k = start; k < items->len; ++k) {
                const PirGlobalItem *sub = &items->data[k];
                if (sub->kind == PIR_GITEM_BYTES) {
                    if (sub->len > 0u) {
                        memcpy(buf + pos, sub->bytes, (size_t)sub->len);
                        pos += sub->len;
                    }
                } else {
                    buf[pos++] = (uint8_t)(sub->int_neg ? (UINT64_C(0) - sub->int_lo) : sub->int_lo);
                }
            }
            PirGlobalItem merged;
            memset(&merged, 0, sizeof(merged));
            merged.kind  = PIR_GITEM_BYTES;
            merged.bytes = buf;
            merged.len   = total_len;
            items->data[start] = merged;
            items->len = start + 1u;
        }
    } else if (strcmp(dir, "ascii") == 0) {
        uint32_t start = items->len;
        uint64_t total_len = 0u;
        do {
            if (p->cur.kind != TOK_STRING) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected string literal in .ascii");
                return false;
            }
            PirGlobalItem it;
            memset(&it, 0, sizeof(it));
            it.kind  = PIR_GITEM_BYTES;
            it.bytes = (const uint8_t *)p->cur.text;
            it.len   = (uint64_t)p->cur.len;
            total_len += it.len;
            advance_tok(p);
            PIR_VEC_PUSH(items, it);
        } while (match_tok(p, TOK_COMMA));
        if (items->len > start + 1u) {
            uint8_t *buf = (total_len > 0u)
                           ? PIR_ARENA_NEW_ARRAY(&p->mod->arena, uint8_t, total_len)
                           : PIR_ARENA_NEW_ARRAY(&p->mod->arena, uint8_t, 1u);
            uint64_t pos = 0u;
            for (uint32_t k = start; k < items->len; ++k) {
                const PirGlobalItem *sub = &items->data[k];
                if (sub->len > 0u) {
                    memcpy(buf + pos, sub->bytes, (size_t)sub->len);
                    pos += sub->len;
                }
            }
            PirGlobalItem merged;
            memset(&merged, 0, sizeof(merged));
            merged.kind  = PIR_GITEM_BYTES;
            merged.bytes = buf;
            merged.len   = total_len;
            items->data[start] = merged;
            items->len = start + 1u;
        }
    } else if (strcmp(dir, "i8") == 0 || strcmp(dir, "i16") == 0 || strcmp(dir, "i32") == 0 ||
               strcmp(dir, "i64") == 0 || strcmp(dir, "i128") == 0 || strcmp(dir, "iptr") == 0) {
        PirType st;
        parse_builtin_type_name(dir, &st);
        do {
            if (p->cur.kind != TOK_INT) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected integer literal in .%s", dir);
                return false;
            }
            PirGlobalItem it;
            memset(&it, 0, sizeof(it));
            it.kind        = PIR_GITEM_INT;
            it.item_scalar = st.u.scalar;
            it.int_lo      = p->cur.int_lo;
            it.int_hi      = p->cur.int_hi;
            it.int_neg     = p->cur.int_neg;
            advance_tok(p);
            PIR_VEC_PUSH(items, it);
        } while (match_tok(p, TOK_COMMA));
    } else if (strcmp(dir, "f16") == 0 || strcmp(dir, "f32") == 0 || strcmp(dir, "f64") == 0) {
        PirScalarType sc = (dir[1] == '1') ? PIR_SCALAR_F16
                         : (dir[1] == '3') ? PIR_SCALAR_F32 : PIR_SCALAR_F64;
        do {
            PirGlobalItem it;
            if (!parse_data_float_elem(p, sc, &it)) return false;
            PIR_VEC_PUSH(items, it);
        } while (match_tok(p, TOK_COMMA));
    } else if (strcmp(dir, "ptr") == 0) {
        do {
            PirGlobalItem it;
            memset(&it, 0, sizeof(it));
            if (is_ident(p, "null")) {
                it.kind        = PIR_GITEM_INT;
                it.item_scalar = PIR_SCALAR_PTR;
                advance_tok(p);
            } else if (p->cur.kind == TOK_INT) {
                it.kind        = PIR_GITEM_INT;
                it.item_scalar = PIR_SCALAR_PTR;
                it.int_lo      = p->cur.int_lo;
                it.int_hi      = p->cur.int_hi;
                it.int_neg     = p->cur.int_neg;
                advance_tok(p);
            } else if (p->cur.kind == TOK_GLOBAL) {
                it.kind     = PIR_GITEM_RELOC;
                it.sym_name = p->cur.text;
                advance_tok(p);
                if (!parse_sym_offset(p, &it.sym_offset)) return false;
            } else {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 'null' or @symbol in .ptr");
                return false;
            }
            PIR_VEC_PUSH(items, it);
        } while (match_tok(p, TOK_COMMA));
    } else if (strcmp(dir, "rel32") == 0) {
        do {
            PirGlobalItem it;
            memset(&it, 0, sizeof(it));
            if (p->cur.kind != TOK_GLOBAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected @target symbol in .rel32");
                return false;
            }
            it.kind     = PIR_GITEM_REL32;
            it.sym_name = p->cur.text;
            advance_tok(p);
            if (p->cur.kind == TOK_PLUS ||
                (p->cur.kind == TOK_INT && p->cur.int_neg) ||
                (p->cur.kind == TOK_MINUS && peek_tok(p)->kind == TOK_INT)) {
                if (!parse_sym_offset(p, &it.sym_offset)) return false;
            }
            if (!expect_tok(p, TOK_MINUS, "'-' in .rel32")) return false;
            if (p->cur.kind != TOK_GLOBAL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected @base symbol after '-' in .rel32");
                return false;
            }
            it.rel_base = p->cur.text;
            advance_tok(p);
            PIR_VEC_PUSH(items, it);
        } while (match_tok(p, TOK_COMMA));
    } else if (strcmp(dir, "zero") == 0) {
        PirGlobalItem it;
        memset(&it, 0, sizeof(it));
        it.kind = PIR_GITEM_ZERO;
        if (p->cur.kind == TOK_INT) {
            if (p->cur.int_neg || p->cur.int_hi != 0u || p->cur.int_lo == 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               ".zero byte count must be a positive 64-bit integer");
                return false;
            }
            it.len = p->cur.int_lo;
            advance_tok(p);
        }
        PIR_VEC_PUSH(items, it);
    } else {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown data item directive '.%s'", dir);
        return false;
    }

    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "unexpected trailing token on data item");
        return false;
    }
    return true;
}

static bool parse_data_decl(Parser *p, PirGlobalSeg seg) {
    uint32_t line = p->cur.line;
    advance_tok(p); /* consume '.rodata' / '.data' / '.tls' */

    PirGlobal g;
    memset(&g, 0, sizeof(g));
    g.src_line = line;
    g.seg      = seg;
    g.type     = pir_type_scalar(PIR_SCALAR_VOID);
    g.dbg_id   = PIR_INVALID_ID;
    parse_opt_linkage(p, &g.linkage, &g.is_weak_extern);

    if (p->cur.kind != TOK_GLOBAL) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected @global symbol name");
        return false;
    }
    g.name = p->cur.text;
    advance_tok(p);

    bool saw_opt = false;
    bool saw_addrspace = false;
    while (match_tok(p, TOK_COMMA)) {
        if (p->cur.kind == TOK_META && p->cur.text && strcmp(p->cur.text, "dbg") == 0) {
            if (g.dbg_id != PIR_INVALID_ID) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate '!dbg' attachment");
                return false;
            }
            advance_tok(p);
            if (!parse_dbg_ref(p, &g.dbg_id)) return false;
            saw_opt = true;
        } else if (is_ident(p, "align")) {
            if (g.align != 0u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'align' clause");
                return false;
            }
            if (!parse_align_clause(p, &g.align)) return false;
            saw_opt = true;
        } else if (is_ident(p, "section")) {
            if (g.section != NULL) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'section' clause");
                return false;
            }
            advance_tok(p);
            if (p->cur.kind != TOK_STRING || token_has_nul(&p->cur) || token_has_newline(&p->cur)) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected valid section string");
                return false;
            }
            g.section = p->cur.text;
            advance_tok(p);
            saw_opt = true;
        } else if (is_ident(p, "addrspace")) {
            if (saw_addrspace) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "duplicate 'addrspace' clause");
                return false;
            }
            advance_tok(p);
            if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                p->cur.int_lo > 65535u) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected address space 0..65535");
                return false;
            }
            g.addrspace = (uint16_t)p->cur.int_lo;
            saw_addrspace = true;
            advance_tok(p);
            saw_opt = true;
        } else if (!g.has_type && !saw_opt) {
            if (!parse_type(p, &g.type)) return false;
            g.has_type = true;
        } else {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "expected 'align', 'addrspace', 'section', or '!dbg' after ','");
            return false;
        }
    }

    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after data header");
        return false;
    }

    if (g.linkage == PIR_LINK_EXTERN) {
        PIR_VEC_PUSH(&p->mod->globals, g);
        return true;
    }

    skip_newlines(p);
    PirGlobalItemVec items = {0};
    while (!is_directive(p, "enddata") && p->cur.kind != TOK_EOF) {
        if (!parse_data_item_line(p, &items)) {
            PIR_VEC_FREE(&items);
            return false;
        }
        skip_newlines(p);
    }
    if (!is_directive(p, "enddata")) {
        PIR_VEC_FREE(&items);
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.enddata'");
        return false;
    }
    advance_tok(p);
    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        PIR_VEC_FREE(&items);
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .enddata");
        return false;
    }

    if (g.has_type) {
        if (items.len == 1u && items.data[0].kind == PIR_GITEM_ZERO && items.data[0].len == 0u) {
            g.is_zeroinit = true;
            g.is_braced   = false;
        } else {
            g.is_braced = (g.type.kind != PIR_TYPE_SCALAR);
            if (items.len > 0u) {
                g.item_count = items.len;
                g.items = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirGlobalItem, items.len);
                memcpy(g.items, items.data, items.len * sizeof(PirGlobalItem));
            }
        }
    } else {
        if (items.len == 1u && items.data[0].kind == PIR_GITEM_ZERO) {
            g.is_zeroinit = true;
            g.is_braced   = false;
            g.flat_size   = items.data[0].len;
            g.item_count  = 1u;
            g.items       = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirGlobalItem, 1u);
            g.items[0]    = items.data[0];
        } else {
            g.is_braced = true;
            if (items.len > 0u) {
                g.item_count = items.len;
                g.items = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirGlobalItem, items.len);
                memcpy(g.items, items.data, items.len * sizeof(PirGlobalItem));
            }
        }
    }
    PIR_VEC_FREE(&items);
    PIR_VEC_PUSH(&p->mod->globals, g);
    return true;
}

static bool parse_alias_decl(Parser *p) {
    uint32_t line = p->cur.line;
    advance_tok(p); /* consume '.alias' */
    PirLinkage linkage = PIR_LINK_INTERNAL;
    bool is_weak_extern = false;
    parse_opt_linkage(p, &linkage, &is_weak_extern);
    if (is_weak_extern || linkage == PIR_LINK_EXTERN) {
        pir_diag_error(p->diag, line, 0u, "alias declaration cannot be extern");
        return false;
    }
    if (p->cur.kind != TOK_GLOBAL) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected alias @symbol name");
        return false;
    }
    PirAlias al;
    al.name     = p->cur.text;
    al.src_line = line;
    al.linkage  = linkage;
    advance_tok(p);
    if (!expect_tok(p, TOK_COMMA, "','")) return false;
    if (p->cur.kind != TOK_GLOBAL) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected target @symbol in .alias");
        return false;
    }
    al.target = p->cur.text;
    advance_tok(p);
    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .alias directive");
        return false;
    }
    PIR_VEC_PUSH(&p->mod->aliases, al);
    return true;
}

static bool parse_proc_decl(Parser *p) {
    uint32_t line = p->cur.line;
    advance_tok(p); /* consume '.proc' */

    PirFunction fn;
    memset(&fn, 0, sizeof(fn));
    fn.src_line = line;
    fn.dbg_id   = PIR_INVALID_ID;
    parse_opt_linkage(p, &fn.linkage, &fn.is_weak_extern);

    if (p->cur.kind != TOK_GLOBAL) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected @procedure name");
        return false;
    }
    fn.name = p->cur.text;
    advance_tok(p);

    bool is_extern = (fn.linkage == PIR_LINK_EXTERN);
    if (!parse_param_list(p, !is_extern, &fn.params, &fn.param_count, &fn.is_variadic)) {
        return false;
    }
    if (!expect_tok(p, TOK_COLON, "':'")) return false;
    if (!parse_ret_type_list(p, &fn.ret_type, &fn.ret_types, &fn.ret_count)) return false;
    if (!parse_fn_cc_and_attrs(p, &fn.cc, &fn.attrs, &fn.section, &fn.cabi_ret, &fn.dbg_id)) return false;
    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .proc header");
        return false;
    }

    PirFuncId func_idx = p->mod->funcs.len;
    PIR_VEC_PUSH(&p->mod->funcs, fn);
    PirFunction *f = &p->mod->funcs.data[func_idx];

    if (is_extern) {
        return true;
    }

    f->is_defined = true;
    skip_newlines(p);
    if ((f->attrs & PIR_FATTR_NAKED) != 0u) {
        if (!is_directive(p, "asm")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                           "naked procedure body must contain a single '.asm \"...\"' directive");
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_STRING || token_has_nul(&p->cur)) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected assembly string in naked procedure");
            return false;
        }
        f->naked_asm = p->cur.text;
        advance_tok(p);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .asm in naked procedure");
            return false;
        }
        skip_newlines(p);
        if (!is_directive(p, "endproc")) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.endproc'");
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .endproc");
            return false;
        }
        return true;
    }

    parser_reset_fn_tables(p);
    /* Index 0 in locs is sentinel "no location". */
    PirSourceLoc zero_loc = { 0u, 0u, 0u, PIR_INVALID_ID, PIR_INVALID_ID };
    PIR_VEC_PUSH(&f->locs, zero_loc);

    /* Bind procedure parameters as ValueIds with def_block == PIR_INVALID_ID. */
    for (uint32_t i = 0u; i < f->param_count; ++i) {
        if (f->params[i].name) {
            f->params[i].val_id = define_value(p, f, f->params[i].name, f->params[i].type,
                                               PIR_INVALID_ID, PIR_INVALID_ID, i, f->src_line);
        }
    }

    while (!is_directive(p, "endproc") && p->cur.kind != TOK_EOF) {
        if (!is_block_label_start(p)) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected basic block label 'name:' or '.endproc'");
            return false;
        }
        const char *lbl = p->cur.text;
        uint32_t bline  = p->cur.line;
        if (!pir_symset_insert(&p->blk_syms, lbl)) {
            pir_diag_error(p->diag, bline, 0u, "duplicate block label '%s'", lbl);
        }
        PirBlock blk;
        memset(&blk, 0, sizeof(blk));
        blk.label    = lbl;
        blk.src_line = bline;
        PirBlockId blk_idx = f->blocks.len;
        PIR_VEC_PUSH(&f->blocks, blk);
        advance_tok(p);

        if (match_tok(p, TOK_LPAREN)) {
            if (p->cur.kind != TOK_RPAREN) {
                do {
                    if (p->cur.kind != TOK_LOCAL) {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected block param '%%name'");
                        return false;
                    }
                    const char *pname = p->cur.text;
                    uint32_t pline    = p->cur.line;
                    advance_tok(p);
                    if (!expect_tok(p, TOK_COLON, "':'")) return false;
                    PirType pty;
                    if (!parse_type(p, &pty)) return false;
                    uint32_t pidx = f->blocks.data[blk_idx].params.len;
                    PirValueId vid = define_value(p, f, pname, pty, blk_idx,
                                                  PIR_INVALID_ID, pidx, pline);
                    PIR_VEC_PUSH(&f->blocks.data[blk_idx].params, vid);
                } while (match_tok(p, TOK_COMMA));
            }
            if (!expect_tok(p, TOK_RPAREN, "')'")) return false;
        }
        if (!expect_tok(p, TOK_COLON, "':'")) return false;
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after block label");
            return false;
        }
        skip_newlines(p);

        uint32_t cur_loc = 0u;
        while (!is_block_label_start(p) && !is_directive(p, "endproc") && p->cur.kind != TOK_EOF) {
            if (is_directive(p, "loc")) {
                advance_tok(p);
                if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                    p->cur.int_lo > UINT32_MAX) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 32-bit file id in .loc");
                    return false;
                }
                PirSourceLoc loc;
                loc.file_id = (uint32_t)p->cur.int_lo;
                advance_tok(p);
                if (!expect_tok(p, TOK_COMMA, "','")) return false;
                if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                    p->cur.int_lo > UINT32_MAX) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 32-bit line in .loc");
                    return false;
                }
                loc.line = (uint32_t)p->cur.int_lo;
                advance_tok(p);
                if (!expect_tok(p, TOK_COMMA, "','")) return false;
                if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u ||
                    p->cur.int_lo > UINT32_MAX) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected 32-bit col in .loc");
                    return false;
                }
                loc.col        = (uint32_t)p->cur.int_lo;
                loc.scope_id   = PIR_INVALID_ID;
                loc.inlined_at = PIR_INVALID_ID;
                advance_tok(p);
                while (match_tok(p, TOK_COMMA)) {
                    if (is_ident(p, "scope")) {
                        if (loc.scope_id != PIR_INVALID_ID) {
                            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                           "duplicate 'scope' in .loc directive");
                            return false;
                        }
                        advance_tok(p);
                        if (!parse_dbg_ref(p, &loc.scope_id)) return false;
                    } else if (is_ident(p, "inlined_at")) {
                        if (loc.inlined_at != PIR_INVALID_ID) {
                            pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                           "duplicate 'inlined_at' in .loc directive");
                            return false;
                        }
                        advance_tok(p);
                        if (!parse_dbg_ref(p, &loc.inlined_at)) return false;
                    } else {
                        pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                       "expected 'scope' or 'inlined_at' in .loc directive");
                        return false;
                    }
                }
                if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                    pir_diag_error(p->diag, p->cur.line, p->cur.col,
                                   "expected newline after .loc directive");
                    return false;
                }
                cur_loc = f->locs.len;
                PIR_VEC_PUSH(&f->locs, loc);
                skip_newlines(p);
                continue;
            }
            if (is_directive(p, "dbg_declare")) {
                if (!parse_dbg_stmt(p, func_idx, blk_idx, cur_loc, PIR_OP_DBG_DECLARE)) return false;
                skip_newlines(p);
                continue;
            }
            if (is_directive(p, "dbg_value")) {
                if (!parse_dbg_stmt(p, func_idx, blk_idx, cur_loc, PIR_OP_DBG_VALUE)) return false;
                skip_newlines(p);
                continue;
            }
            if (p->cur.kind == TOK_DOT_IDENT) {
                pir_diag_error(p->diag, p->cur.line, p->cur.col,
                               "unexpected directive '.%s' inside procedure", p->cur.text ? p->cur.text : "");
                return false;
            }
            if (!parse_instruction(p, func_idx, blk_idx, cur_loc)) {
                return false;
            }
            skip_newlines(p);
        }
    }
    if (!is_directive(p, "endproc")) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.endproc'");
        return false;
    }
    advance_tok(p);
    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .endproc");
        return false;
    }
    return true;
}

/* =========================================================================
 * Post-Parse Name & Type Resolution
 * ========================================================================= */

static PirOperand *get_operand_slot(PirInst *inst, int which_target, uint32_t op_idx) {
    if (which_target < 0) {
        return &inst->operands[op_idx];
    }
    if (which_target == 0) return &inst->targets[0].args[op_idx];
    if (which_target == 1) return &inst->targets[1].args[op_idx];
    return &inst->switch_cases[which_target - 2].target.args[op_idx];
}

static void resolve_branch_arg_literals(PirFunction *fn, PirBranchTarget *bt) {
    if (bt->target >= fn->blocks.len) return;
    const PirBlock *dst = &fn->blocks.data[bt->target];
    for (uint32_t k = 0u; k < bt->arg_count && k < dst->params.len; ++k) {
        PirType pty = fn->values.data[dst->params.data[k]].type;
        assign_literal_type(&bt->args[k], pty);
    }
}

static void resolve_sym_ops(const PirModule *mod, PirOperand *ops, uint32_t count,
                            const PirSymMap *glob_map, const PirSymMap *func_map) {
    for (uint32_t k = 0u; k < count; ++k) {
        if (ops[k].kind != PIR_OPER_SYM || !ops[k].u.sym.name) {
            continue;
        }
        if (ops[k].u.sym.id == PIR_INVALID_ID) {
            uint32_t id = 0u;
            if (pir_symmap_get(glob_map, ops[k].u.sym.name, &id)) {
                ops[k].u.sym.is_func = false;
                ops[k].u.sym.id      = id;
            } else if (pir_symmap_get(func_map, ops[k].u.sym.name, &id)) {
                ops[k].u.sym.is_func = true;
                ops[k].u.sym.id      = id;
            }
        }
        if (!ops[k].has_explicit_type) {
            if (!ops[k].u.sym.is_func && ops[k].u.sym.id < mod->globals.len) {
                uint16_t as = mod->globals.data[ops[k].u.sym.id].addrspace;
                if (as != 0u) ops[k].type = pir_type_ptr_as(as);
            }
        }
    }
}

static bool extern_func_well_formed(const PirFunction *fn) {
    if ((fn->attrs & PIR_FATTR_NAKED) != 0u) return false;
    if ((fn->attrs & PIR_FATTR_INLINE) != 0u &&
        (fn->attrs & PIR_FATTR_NOINLINE) != 0u) return false;
    if ((fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u &&
        (fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u) return false;
    if (fn->section != NULL || fn->dbg_id != PIR_INVALID_ID) return false;
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        if ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u &&
            (pd->attrs & PIR_PATTR_ZEROEXT) != 0u) return false;
        if ((pd->attrs & PIR_PATTR_NOALIAS) != 0u &&
            !(pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_PTR)) {
            return false;
        }
        if (pd->name && pd->name[0] != '\0') {
            for (uint32_t j = 0u; j < i; ++j) {
                if (fn->params[j].name && strcmp(fn->params[j].name, pd->name) == 0) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool extern_global_well_formed(const PirGlobal *g) {
    if (g->align != 0u && (!pir_is_pow2_u32(g->align) || g->align > (1u << 28))) return false;
    if (g->section != NULL || g->dbg_id != PIR_INVALID_ID) return false;
    if (g->has_type) {
        if (g->type.kind == PIR_TYPE_SCALAR &&
            (g->type.u.scalar == PIR_SCALAR_VOID || g->type.u.scalar == PIR_SCALAR_VALIST)) {
            return false;
        }
        if (g->type.kind == PIR_TYPE_VECTOR && g->type.u.vec == PIR_VEC_NONE) {
            return false;
        }
    }
    return true;
}

static bool func_sigs_compatible(const PirFunction *ext, const PirFunction *def) {
    uint32_t arc = pir_fn_ret_count(ext);
    uint32_t brc = pir_fn_ret_count(def);
    const uint32_t ret_ext_mask   = PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT;
    const uint32_t pattr_ext_mask = PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT;
    const uint32_t inl_mask       = PIR_FATTR_INLINE | PIR_FATTR_NOINLINE;
    if (ext->cc != def->cc || ext->is_variadic != def->is_variadic ||
        ext->param_count != def->param_count || arc != brc ||
        (ext->attrs & ret_ext_mask) != (def->attrs & ret_ext_mask) ||
        ((ext->attrs & inl_mask) != 0u && (ext->attrs & inl_mask) != (def->attrs & inl_mask)) ||
        !pir_cabi_ret_eq(&ext->cabi_ret, &def->cabi_ret)) {
        return false;
    }
    for (uint32_t r = 0u; r < arc; ++r) {
        if (!pir_type_eq(pir_fn_ret_type(ext, r), pir_fn_ret_type(def, r))) return false;
    }
    for (uint32_t i = 0u; i < ext->param_count; ++i) {
        if (!pir_param_abi_eq(&ext->params[i], &def->params[i]) ||
            (ext->params[i].attrs & pattr_ext_mask) != (def->params[i].attrs & pattr_ext_mask)) {
            return false;
        }
    }
    return true;
}

static void remap_sym_ops(PirOperand *ops, uint32_t count,
                          const uint32_t *glob_remap, uint32_t orig_nglobs,
                          const uint32_t *func_remap, uint32_t orig_nfuncs) {
    for (uint32_t k = 0u; k < count; ++k) {
        if (ops[k].kind != PIR_OPER_SYM || ops[k].u.sym.id == PIR_INVALID_ID) continue;
        if (ops[k].u.sym.is_func) {
            if (ops[k].u.sym.id < orig_nfuncs) ops[k].u.sym.id = func_remap[ops[k].u.sym.id];
        } else {
            if (ops[k].u.sym.id < orig_nglobs) ops[k].u.sym.id = glob_remap[ops[k].u.sym.id];
        }
    }
}

/* Merge matching `extern` declarations when a compatible definition exists in the same module. */
static void merge_extern_decls(Parser *p) {
    PirModule *mod = p->mod;
    uint32_t orig_nfuncs = mod->funcs.len;
    uint32_t orig_nglobs = mod->globals.len;
    if (orig_nfuncs == 0u && orig_nglobs == 0u) return;

    PirSymMap def_funcs;
    PirSymMap def_globs;
    pir_symmap_init(&def_funcs, orig_nfuncs + 1u);
    pir_symmap_init(&def_globs, orig_nglobs + 1u);
    for (uint32_t i = 0u; i < orig_nfuncs; ++i) {
        if (mod->funcs.data[i].is_defined) {
            pir_symmap_put_if_absent(&def_funcs, mod->funcs.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < orig_nglobs; ++i) {
        if (mod->globals.data[i].linkage != PIR_LINK_EXTERN) {
            pir_symmap_put_if_absent(&def_globs, mod->globals.data[i].name, i);
        }
    }

    uint32_t *func_remap = (uint32_t *)malloc((orig_nfuncs + 1u) * sizeof(uint32_t));
    uint32_t *glob_remap = (uint32_t *)malloc((orig_nglobs + 1u) * sizeof(uint32_t));
    if (!func_remap || !glob_remap) abort();

    uint32_t new_nf = 0u;
    bool any_dropped = false;
    for (uint32_t i = 0u; i < orig_nfuncs; ++i) {
        PirFunction *fn = &mod->funcs.data[i];
        uint32_t def_id = PIR_INVALID_ID;
        if (!fn->is_defined && fn->linkage == PIR_LINK_EXTERN &&
            pir_symmap_get(&def_funcs, fn->name, &def_id)) {
            uint32_t cur_def = (def_id < i) ? func_remap[def_id] : def_id;
            if (!extern_func_well_formed(fn)) {
                func_remap[i] = new_nf;
                if (new_nf != i) mod->funcs.data[new_nf] = *fn;
                new_nf++;
                continue;
            }
            if (!func_sigs_compatible(fn, &mod->funcs.data[cur_def])) {
                pir_diag_error(p->diag, fn->src_line, 0u,
                               "extern declaration '@%s' does not match definition in same module",
                               fn->name);
                func_remap[i] = new_nf;
                if (new_nf != i) mod->funcs.data[new_nf] = *fn;
                new_nf++;
                continue;
            }
            /* Mark to remap to def_id's compacted index in second pass. */
            func_remap[i] = PIR_INVALID_ID;
            any_dropped = true;
            continue;
        }
        func_remap[i] = new_nf;
        if (new_nf != i) mod->funcs.data[new_nf] = *fn;
        new_nf++;
    }
    mod->funcs.len = new_nf;

    uint32_t new_ng = 0u;
    for (uint32_t i = 0u; i < orig_nglobs; ++i) {
        PirGlobal *g = &mod->globals.data[i];
        uint32_t def_id = PIR_INVALID_ID;
        if (g->linkage == PIR_LINK_EXTERN && pir_symmap_get(&def_globs, g->name, &def_id)) {
            uint32_t cur_def = (def_id < i) ? glob_remap[def_id] : def_id;
            const PirGlobal *dg = &mod->globals.data[cur_def];
            if (!extern_global_well_formed(g)) {
                glob_remap[i] = new_ng;
                if (new_ng != i) mod->globals.data[new_ng] = *g;
                new_ng++;
                continue;
            }
            if (g->seg != dg->seg || g->addrspace != dg->addrspace ||
                (g->has_type && dg->has_type && !pir_type_eq(g->type, dg->type))) {
                pir_diag_error(p->diag, g->src_line, 0u,
                               "extern global '@%s' does not match definition in same module",
                               g->name);
                glob_remap[i] = new_ng;
                if (new_ng != i) mod->globals.data[new_ng] = *g;
                new_ng++;
                continue;
            }
            glob_remap[i] = PIR_INVALID_ID;
            any_dropped = true;
            continue;
        }
        glob_remap[i] = new_ng;
        if (new_ng != i) mod->globals.data[new_ng] = *g;
        new_ng++;
    }
    mod->globals.len = new_ng;

    if (any_dropped) {
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            PirFunction *fn = &mod->funcs.data[fi];
            for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
                PirInst *inst = &fn->insts.data[ii];
                remap_sym_ops(inst->operands, inst->operand_count,
                              glob_remap, orig_nglobs, func_remap, orig_nfuncs);
                uint32_t nt = pir_inst_target_count(inst);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(inst, ti);
                    remap_sym_ops(bt->args, bt->arg_count,
                                  glob_remap, orig_nglobs, func_remap, orig_nfuncs);
                }
            }
        }
    }

    free(func_remap);
    free(glob_remap);
    pir_symmap_destroy(&def_funcs);
    pir_symmap_destroy(&def_globs);
}

static void freeze_bare_null_args(PirInst *inst, uint32_t first_var_arg) {
    for (uint32_t a = first_var_arg; a < inst->operand_count; ++a) {
        if (inst->operands[a].kind == PIR_OPER_IMM_INT &&
            !inst->operands[a].has_explicit_type &&
            inst->operands[a].type.kind == PIR_TYPE_SCALAR &&
            inst->operands[a].type.u.scalar == PIR_SCALAR_PTR) {
            inst->operands[a].has_explicit_type = true;
        }
    }
}

static bool resolve_module(Parser *p) {
    PirModule *mod = p->mod;

    /* 1. Check that all referenced named aggregates were defined. */
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        if (mod->agg_types.data[i].name && !is_agg_defined(p, i)) {
            pir_diag_error(p->diag, mod->agg_types.data[i].src_line, 0u,
                           "undefined aggregate type '@%s'", mod->agg_types.data[i].name);
        }
    }

    /* 2. Resolve branch target labels -> PirBlockId in O(1) per target. */
    PirSymMap blk_map;
    memset(&blk_map, 0, sizeof(blk_map));
    PirFuncId blk_map_fn = PIR_INVALID_ID;
    for (uint32_t i = 0u; i < p->pending_targets.len; ++i) {
        PendingTarget *pt = &p->pending_targets.data[i];
        PirFunction *fn = &mod->funcs.data[pt->func_idx];
        if (pt->func_idx != blk_map_fn) {
            if (blk_map.cap == 0u) pir_symmap_init(&blk_map, fn->blocks.len + 1u);
            else pir_symmap_clear(&blk_map);
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                pir_symmap_put_if_absent(&blk_map, fn->blocks.data[b].label, b);
            }
            blk_map_fn = pt->func_idx;
        }
        PirBlockId bid = PIR_INVALID_ID;
        if (!pir_symmap_get(&blk_map, pt->label, &bid)) {
            pir_diag_error(p->diag, pt->line, 0u, "undefined block label '%s'", pt->label);
            continue;
        }
        PirInst *inst = &fn->insts.data[pt->inst_idx];
        if (pt->which_target == 0)      inst->targets[0].target = bid;
        else if (pt->which_target == 1) inst->targets[1].target = bid;
        else inst->switch_cases[pt->which_target - 2].target.target = bid;
    }
    pir_symmap_destroy(&blk_map);

    /* 3. Resolve @Sig references on call_indirect / invoke_indirect in O(1). */
    PirSymMap sig_map;
    pir_symmap_init(&sig_map, mod->sigs.len + 1u);
    for (uint32_t s = 0u; s < mod->sigs.len; ++s) {
        pir_symmap_put_if_absent(&sig_map, mod->sigs.data[s].name, s);
    }
    for (uint32_t i = 0u; i < p->pending_sigs.len; ++i) {
        PendingSigRef *sr = &p->pending_sigs.data[i];
        PirSigId sid = PIR_INVALID_ID;
        if (!pir_symmap_get(&sig_map, sr->sig_name, &sid)) {
            pir_diag_error(p->diag, sr->line, 0u, "undefined signature '@%s'", sr->sig_name);
            continue;
        }
        PirFunction *fn = &mod->funcs.data[sr->func_idx];
        PirInst *inst = &fn->insts.data[sr->inst_idx];
        inst->sig_id = sid;
        const PirSigDef *sig = &mod->sigs.data[sid];
        inst->ty = sig->ret_type;
        uint32_t rc = pir_inst_result_count(inst);
        uint32_t src_n = pir_sig_ret_count(sig);
        for (uint32_t r = 0u; r < rc && r < src_n; ++r) {
            PirValueId rv = pir_inst_result(inst, r);
            if (rv != PIR_INVALID_ID) {
                fn->values.data[rv].type = pir_sig_ret_type(sig, r);
            }
        }
    }
    pir_symmap_destroy(&sig_map);

    /* 4. Resolve direct call/invoke callee symbols, global/func/alias sym IDs, & literal types. */
    PirSymMap func_map;
    PirSymMap glob_map;
    pir_symmap_init(&func_map, mod->funcs.len + mod->aliases.len + 1u);
    pir_symmap_init(&glob_map, mod->globals.len + mod->aliases.len + 1u);
    /* Prefer defined entries over extern declarations so extern+def coexistence binds to def. */
    for (uint32_t c = 0u; c < mod->funcs.len; ++c) {
        if (mod->funcs.data[c].is_defined) {
            pir_symmap_put_if_absent(&func_map, mod->funcs.data[c].name, c);
        }
    }
    for (uint32_t c = 0u; c < mod->funcs.len; ++c) {
        pir_symmap_put_if_absent(&func_map, mod->funcs.data[c].name, c);
    }
    for (uint32_t g = 0u; g < mod->globals.len; ++g) {
        if (mod->globals.data[g].linkage != PIR_LINK_EXTERN) {
            pir_symmap_put_if_absent(&glob_map, mod->globals.data[g].name, g);
        }
    }
    for (uint32_t g = 0u; g < mod->globals.len; ++g) {
        pir_symmap_put_if_absent(&glob_map, mod->globals.data[g].name, g);
    }
    for (uint32_t a = 0u; a < mod->aliases.len; ++a) {
        uint32_t tid = PIR_INVALID_ID;
        if (pir_symmap_get(&func_map, mod->aliases.data[a].target, &tid)) {
            pir_symmap_put_if_absent(&func_map, mod->aliases.data[a].name, tid);
        } else if (pir_symmap_get(&glob_map, mod->aliases.data[a].target, &tid)) {
            pir_symmap_put_if_absent(&glob_map, mod->aliases.data[a].name, tid);
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *inst = &fn->insts.data[ii];
            if (inst->op == PIR_OP_CALL || inst->op == PIR_OP_INVOKE ||
                inst->op == PIR_OP_TAILCALL) {
                const char *cname = inst->operands[0].u.sym.name;
                PirFuncId cid = PIR_INVALID_ID;
                if (pir_symmap_get(&func_map, cname, &cid)) {
                    inst->operands[0].u.sym.is_func = true;
                    inst->operands[0].u.sym.id      = cid;
                }
                if (inst->sig_id < mod->sigs.len) {
                    /* Direct call signature override `call @fn : @Sig(...)`. */
                    const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
                    for (uint32_t a = 1u; a < inst->operand_count && (a - 1u) < sig->param_count; ++a) {
                        assign_literal_type(&inst->operands[a], sig->params[a - 1u].type);
                    }
                    freeze_bare_null_args(inst, 1u + sig->param_count);
                    if (inst->op == PIR_OP_INVOKE) {
                        uint32_t src_n = pir_sig_ret_count(sig);
                        for (uint32_t k = 0u; k < inst->targets[0].arg_count; ++k) {
                            if (inst->targets[0].args[k].kind == PIR_OPER_INVOKE_RET) {
                                uint32_t ri = inst->targets[0].args[k].u.invoke_ret.index;
                                inst->targets[0].args[k].type = (ri < src_n) ? pir_sig_ret_type(sig, ri) : sig->ret_type;
                            }
                        }
                    }
                } else if (cid != PIR_INVALID_ID) {
                    const PirFunction *callee = &mod->funcs.data[cid];
                    inst->ty = callee->ret_type;
                    uint32_t rc = pir_inst_result_count(inst);
                    uint32_t crc = pir_fn_ret_count(callee);
                    for (uint32_t r = 0u; r < rc && r < crc; ++r) {
                        PirValueId rv = pir_inst_result(inst, r);
                        if (rv != PIR_INVALID_ID) {
                            fn->values.data[rv].type = pir_fn_ret_type(callee, r);
                        }
                    }
                    for (uint32_t a = 1u; a < inst->operand_count && (a - 1u) < callee->param_count; ++a) {
                        assign_literal_type(&inst->operands[a], callee->params[a - 1u].type);
                    }
                    freeze_bare_null_args(inst, 1u + callee->param_count);
                    if (inst->op == PIR_OP_INVOKE) {
                        for (uint32_t k = 0u; k < inst->targets[0].arg_count; ++k) {
                            if (inst->targets[0].args[k].kind == PIR_OPER_INVOKE_RET) {
                                uint32_t ri = inst->targets[0].args[k].u.invoke_ret.index;
                                inst->targets[0].args[k].type = (ri < crc) ? pir_fn_ret_type(callee, ri) : callee->ret_type;
                            }
                        }
                    }
                } else {
                    freeze_bare_null_args(inst, 1u);
                }
            } else if (inst->op == PIR_OP_CALL_INDIRECT || inst->op == PIR_OP_INVOKE_INDIRECT ||
                       inst->op == PIR_OP_TAILCALL_INDIRECT) {
                if (inst->sig_id < mod->sigs.len) {
                    const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
                    for (uint32_t a = 1u; a < inst->operand_count && (a - 1u) < sig->param_count; ++a) {
                        assign_literal_type(&inst->operands[a], sig->params[a - 1u].type);
                    }
                    freeze_bare_null_args(inst, 1u + sig->param_count);
                    if (inst->op == PIR_OP_INVOKE_INDIRECT) {
                        uint32_t src_n = pir_sig_ret_count(sig);
                        for (uint32_t k = 0u; k < inst->targets[0].arg_count; ++k) {
                            if (inst->targets[0].args[k].kind == PIR_OPER_INVOKE_RET) {
                                uint32_t ri = inst->targets[0].args[k].u.invoke_ret.index;
                                inst->targets[0].args[k].type = (ri < src_n) ? pir_sig_ret_type(sig, ri) : sig->ret_type;
                            }
                        }
                    }
                } else {
                    freeze_bare_null_args(inst, 1u);
                }
            }

            /* Resolve all remaining global/func symbol operand IDs for O(1) downstream lookups. */
            resolve_sym_ops(mod, inst->operands, inst->operand_count, &glob_map, &func_map);

            /* Propagate global addrspace to addr @g results. */
            if (inst->op == PIR_OP_ADDR && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_SYM &&
                inst->operands[0].type.kind == PIR_TYPE_SCALAR &&
                inst->operands[0].type.u.scalar == PIR_SCALAR_PTR &&
                inst->operands[0].type.addrspace != 0u) {
                PirType pty = inst->operands[0].type;
                inst->ty = pty;
                if (inst->results[0] != PIR_INVALID_ID) {
                    fn->values.data[inst->results[0]].type = pty;
                }
            }

            /* Resolve branch target literal types & symbol operand IDs. */
            uint32_t nt = pir_inst_target_count(inst);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(inst, ti);
                resolve_branch_arg_literals(fn, bt);
                resolve_sym_ops(mod, bt->args, bt->arg_count, &glob_map, &func_map);
            }
        }
    }
    pir_symmap_destroy(&glob_map);
    pir_symmap_destroy(&func_map);

    /* 5. Resolve %val references using O(1) hash-indexed name buckets + dominator lookup. */
    PirFuncId idx_fn_id = PIR_INVALID_ID;
    uint32_t *ht_head   = NULL;
    uint32_t *ht_next   = NULL;
    uint32_t  ht_mask   = 0u;
    bool      dom_built = false;
    PirCfg    dom_cfg;
    PirDom    dom_tree;
    memset(&dom_cfg, 0, sizeof(dom_cfg));
    memset(&dom_tree, 0, sizeof(dom_tree));

    for (uint32_t i = 0u; i < p->pending_vals.len; ++i) {
        PendingValRef *vr = &p->pending_vals.data[i];
        PirFunction *fn = &mod->funcs.data[vr->func_idx];
        if (idx_fn_id != vr->func_idx) {
            if (dom_built) {
                pir_dom_destroy(&dom_tree);
                pir_cfg_destroy(&dom_cfg);
                dom_built = false;
            }
            free(ht_head);
            free(ht_next);
            uint32_t nv = fn->values.len;
            uint32_t nbuck = 64u;
            while (nbuck < nv * 2u && nbuck < (1u << 24)) nbuck <<= 1u;
            ht_mask = nbuck - 1u;
            ht_head = (uint32_t *)malloc(nbuck * sizeof(uint32_t));
            ht_next = (uint32_t *)malloc((nv + 1u) * sizeof(uint32_t));
            if (!ht_head || !ht_next) abort();
            for (uint32_t b = 0u; b < nbuck; ++b) ht_head[b] = PIR_INVALID_ID;
            /* Insert in reverse so traversing each bucket visits lower ValueIds first. */
            for (uint32_t v = nv; v > 0u; --v) {
                uint32_t vid = v - 1u;
                uint32_t bkt = pir_fnv1a_str(fn->values.data[vid].name) & ht_mask;
                ht_next[vid] = ht_head[bkt];
                ht_head[bkt] = vid;
            }
            idx_fn_id = vr->func_idx;
        }

        uint32_t bkt = pir_fnv1a_str(vr->name) & ht_mask;
        PirValueId found = PIR_INVALID_ID;

        /* Prefer definition in the same block (supports same-named block params in nested blocks). */
        for (uint32_t v = ht_head[bkt]; v != PIR_INVALID_ID; v = ht_next[v]) {
            if (fn->values.data[v].def_block == vr->use_block &&
                strcmp(fn->values.data[v].name, vr->name) == 0) {
                found = v;
                break;
            }
        }
        if (found == PIR_INVALID_ID) {
            /* Next prefer non-block-param defs (function params or instruction results). */
            for (uint32_t v = ht_head[bkt]; v != PIR_INVALID_ID; v = ht_next[v]) {
                if ((fn->values.data[v].def_block == PIR_INVALID_ID ||
                     fn->values.data[v].def_inst != PIR_INVALID_ID) &&
                    strcmp(fn->values.data[v].name, vr->name) == 0) {
                    found = v;
                    break;
                }
            }
        }
        if (found == PIR_INVALID_ID) {
            /* Collect same-named block params in this bucket. */
            uint32_t bp_cnt = 0u;
            PirValueId single_bp = PIR_INVALID_ID;
            for (uint32_t v = ht_head[bkt]; v != PIR_INVALID_ID; v = ht_next[v]) {
                if (fn->values.data[v].def_block != PIR_INVALID_ID &&
                    fn->values.data[v].def_inst == PIR_INVALID_ID &&
                    strcmp(fn->values.data[v].name, vr->name) == 0) {
                    single_bp = v;
                    bp_cnt++;
                }
            }
            if (bp_cnt == 1u) {
                found = single_bp;
            } else if (bp_cnt > 1u) {
                if (!dom_built) {
                    pir_cfg_build(&dom_cfg, fn);
                    pir_dom_build(&dom_tree, &dom_cfg);
                    dom_built = true;
                }
                if (vr->use_block < dom_cfg.num_blocks && dom_cfg.reachable[vr->use_block]) {
                    uint32_t cur_b = dom_tree.idom[vr->use_block];
                    while (cur_b != UINT32_MAX && cur_b != vr->use_block) {
                        for (uint32_t v = ht_head[bkt]; v != PIR_INVALID_ID; v = ht_next[v]) {
                            if (fn->values.data[v].def_block == cur_b &&
                                fn->values.data[v].def_inst == PIR_INVALID_ID &&
                                strcmp(fn->values.data[v].name, vr->name) == 0) {
                                found = v;
                                break;
                            }
                        }
                        if (found != PIR_INVALID_ID) break;
                        uint32_t next_b = dom_tree.idom[cur_b];
                        if (next_b == cur_b) break;
                        cur_b = next_b;
                    }
                } else if (vr->use_block < dom_cfg.num_blocks) {
                    /* Unreachable block: BFS backward through CFG predecessors to find ancestor block param. */
                    uint8_t *vis = (uint8_t *)calloc(dom_cfg.num_blocks, 1u);
                    uint32_t *q = (uint32_t *)malloc(dom_cfg.num_blocks * sizeof(uint32_t));
                    if (!vis || !q) abort();
                    uint32_t qh = 0u, qt = 0u;
                    vis[vr->use_block] = 1u;
                    q[qt++] = vr->use_block;
                    while (qh < qt && found == PIR_INVALID_ID) {
                        uint32_t cur_b = q[qh++];
                        for (uint32_t pi = 0u; pi < dom_cfg.preds[cur_b].len; ++pi) {
                            uint32_t pb = dom_cfg.preds[cur_b].data[pi];
                            if (pb >= dom_cfg.num_blocks || vis[pb]) continue;
                            vis[pb] = 1u;
                            for (uint32_t v = ht_head[bkt]; v != PIR_INVALID_ID; v = ht_next[v]) {
                                if (fn->values.data[v].def_block == pb &&
                                    fn->values.data[v].def_inst == PIR_INVALID_ID &&
                                    strcmp(fn->values.data[v].name, vr->name) == 0) {
                                    found = v;
                                    break;
                                }
                            }
                            if (found != PIR_INVALID_ID) break;
                            q[qt++] = pb;
                        }
                    }
                    free(q);
                    free(vis);
                }
            }
        }
        if (found == PIR_INVALID_ID) {
            for (uint32_t v = ht_head[bkt]; v != PIR_INVALID_ID; v = ht_next[v]) {
                if (strcmp(fn->values.data[v].name, vr->name) == 0) {
                    found = v;
                    break;
                }
            }
        }
        if (found == PIR_INVALID_ID) {
            pir_diag_error(p->diag, vr->line, 0u, "undefined SSA value '%%%s'", vr->name);
            continue;
        }
        PirInst *inst = &fn->insts.data[vr->inst_idx];
        PirOperand *slot = get_operand_slot(inst, vr->which_target, vr->op_idx);
        slot->u.val = found;
        if (!slot->has_explicit_type) {
            slot->type = fn->values.data[found].type;
        }
    }
    if (dom_built) {
        pir_dom_destroy(&dom_tree);
        pir_cfg_destroy(&dom_cfg);
    }
    free(ht_head);
    free(ht_next);

    /* 5b. Propagate non-zero ptr(N) address spaces through pointer-preserving ops. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        bool changed = true;
        while (changed) {
            changed = false;
            for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
                PirInst *inst = &fn->insts.data[ii];
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL &&
                        inst->operands[k].u.val < fn->values.len &&
                        !inst->operands[k].has_explicit_type) {
                        inst->operands[k].type = fn->values.data[inst->operands[k].u.val].type;
                    }
                }
                if ((inst->op == PIR_OP_PTR_ADD || inst->op == PIR_OP_FIELD_PTR ||
                     inst->op == PIR_OP_ELEM_PTR) &&
                    inst->operand_count >= 1u &&
                    inst->operands[0].type.kind == PIR_TYPE_SCALAR &&
                    inst->operands[0].type.u.scalar == PIR_SCALAR_PTR &&
                    inst->results[0] < fn->values.len) {
                    uint16_t as = inst->operands[0].type.addrspace;
                    if (fn->values.data[inst->results[0]].type.addrspace != as) {
                        fn->values.data[inst->results[0]].type.addrspace = as;
                        changed = true;
                    }
                }
            }
        }
        /* Refresh branch target argument types after addrspace propagation. */
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *inst = &fn->insts.data[ii];
            uint32_t nt = pir_inst_target_count(inst);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(inst, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL &&
                        bt->args[k].u.val < fn->values.len &&
                        !bt->args[k].has_explicit_type) {
                        bt->args[k].type = fn->values.data[bt->args[k].u.val].type;
                    }
                }
            }
        }
    }

    /* 6. Merge matching extern + definition declarations cleanly before verification. */
    if (!pir_diag_has_errors(p->diag)) {
        merge_extern_decls(p);
    }

    return !pir_diag_has_errors(p->diag);
}

static bool parse_dbg_str(Parser *p, const char **out) {
    if (p->cur.kind != TOK_STRING || token_has_nul(&p->cur)) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected string in debug record");
        return false;
    }
    *out = p->cur.text;
    advance_tok(p);
    return true;
}

static bool parse_dbg_u32(Parser *p, uint32_t *out) {
    if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u || p->cur.int_lo > UINT32_MAX) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected unsigned 32-bit integer in debug record");
        return false;
    }
    *out = (uint32_t)p->cur.int_lo;
    advance_tok(p);
    return true;
}

static bool parse_dbg_u64(Parser *p, uint64_t *out) {
    if (p->cur.kind != TOK_INT || p->cur.int_neg || p->cur.int_hi != 0u) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected unsigned 64-bit integer in debug record");
        return false;
    }
    *out = p->cur.int_lo;
    advance_tok(p);
    return true;
}

static bool parse_dbg_i64(Parser *p, int64_t *out) {
    if (p->cur.kind != TOK_INT || p->cur.int_hi != 0u) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected signed 64-bit integer in debug record");
        return false;
    }
    uint64_t mag = p->cur.int_lo;
    if (p->cur.int_neg ? (mag > (uint64_t)INT64_MAX + 1u) : (mag > (uint64_t)INT64_MAX)) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "signed 64-bit integer out of range in debug record");
        return false;
    }
    *out = p->cur.int_neg ? (int64_t)(UINT64_C(0) - mag) : (int64_t)mag;
    advance_tok(p);
    return true;
}

static bool mark_dbg_field(Parser *p, uint32_t *seen, uint32_t bit,
                           uint32_t line, const char *key, const char *dir_name) {
    if ((*seen & bit) != 0u) {
        pir_diag_error(p->diag, line, 0u, "duplicate field '%s' in .%s", key, dir_name);
        return false;
    }
    *seen |= bit;
    return true;
}

static bool parse_dbg_decl(Parser *p) {
    uint32_t line = p->cur.line;
    const char *dir_name = p->cur.text;
    static const struct { const char *name; PirDbgKind kind; } kinds[] = {
        { "dbg_cu",        PIR_DBG_CU        },
        { "dbg_namespace", PIR_DBG_NAMESPACE },
        { "dbg_proc",      PIR_DBG_FUNC      },
        { "dbg_scope",     PIR_DBG_SCOPE     },
        { "dbg_loc",       PIR_DBG_LOC       },
        { "dbg_base",      PIR_DBG_BASE      },
        { "dbg_derived",   PIR_DBG_DERIVED   },
        { "dbg_array",     PIR_DBG_ARRAY     },
        { "dbg_composite", PIR_DBG_COMPOSITE },
        { "dbg_enum",      PIR_DBG_ENUM      },
        { "dbg_subrange",  PIR_DBG_SUBRANGE  },
        { "dbg_proc_type", PIR_DBG_FUNC_TYPE },
        { "dbg_global",    PIR_DBG_GLOBAL    },
        { "dbg_var",       PIR_DBG_VAR       }
    };
    PirDbgKind kind = PIR_DBG_NONE;
    for (size_t i = 0u; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
        if (strcmp(dir_name, kinds[i].name) == 0) { kind = kinds[i].kind; break; }
    }
    if (kind == PIR_DBG_NONE) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown debug directive '.%s'", dir_name);
        return false;
    }
    advance_tok(p);

    if (p->cur.kind != TOK_META) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected metadata '!id' after '.%s'", dir_name);
        return false;
    }
    const char *id_name = p->cur.text;
    advance_tok(p);

    PirDbgId id = intern_dbg_id(p, id_name, line);
    if (p->mod->dbg_recs.data[id].kind != PIR_DBG_NONE) {
        pir_diag_error(p->diag, line, 0u, "duplicate debug record '!%s'", id_name);
        return false;
    }

    PirDbgRec rec;
    memset(&rec, 0, sizeof(rec));
    rec.id_name  = id_name;
    rec.kind     = kind;
    rec.src_line = line;
    /* Initialize PirDbgId fields to PIR_INVALID_ID */
    switch (kind) {
        case PIR_DBG_NAMESPACE: rec.u.ns.parent = PIR_INVALID_ID; break;
        case PIR_DBG_FUNC:      rec.u.func.type_id = PIR_INVALID_ID; rec.u.func.scope = PIR_INVALID_ID; break;
        case PIR_DBG_SCOPE:     rec.u.scope.parent = PIR_INVALID_ID; break;
        case PIR_DBG_LOC:       rec.u.loc.scope = PIR_INVALID_ID; rec.u.loc.inlined_at = PIR_INVALID_ID; break;
        case PIR_DBG_DERIVED:   rec.u.derived.base = PIR_INVALID_ID; break;
        case PIR_DBG_ARRAY:     rec.u.array.elem = PIR_INVALID_ID; break;
        case PIR_DBG_ENUM:      rec.u.en.base = PIR_INVALID_ID; break;
        case PIR_DBG_SUBRANGE:  rec.u.subrange.base = PIR_INVALID_ID; break;
        case PIR_DBG_FUNC_TYPE: rec.u.func_type.ret = PIR_INVALID_ID; break;
        case PIR_DBG_GLOBAL:    rec.u.global.type_id = PIR_INVALID_ID; rec.u.global.scope = PIR_INVALID_ID; break;
        case PIR_DBG_VAR:       rec.u.var.type_id = PIR_INVALID_ID; rec.u.var.scope = PIR_INVALID_ID; break;
        case PIR_DBG_NONE: case PIR_DBG_CU: case PIR_DBG_BASE: case PIR_DBG_COMPOSITE: break;
    }

    uint32_t seen_fields = 0u;
    while (match_tok(p, TOK_COMMA)) {
        if (p->cur.kind != TOK_IDENT || !p->cur.text) {
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected field name in .%s", dir_name);
            return false;
        }
        const char *k = p->cur.text;
        uint32_t fline = p->cur.line;
        advance_tok(p);
        if (!expect_tok(p, TOK_EQ, "'='")) return false;

        bool ok = false;
        if (kind == PIR_DBG_CU) {
            if (strcmp(k, "producer") == 0)      ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.cu.producer);
            else if (strcmp(k, "lang") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_str(p, &rec.u.cu.lang);
            else if (strcmp(k, "dir") == 0)      ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_str(p, &rec.u.cu.dir);
            else if (strcmp(k, "opt") == 0)      ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.cu.opt);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_cu", k);
        } else if (kind == PIR_DBG_NAMESPACE) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.ns.name);
            else if (strcmp(k, "parent") == 0)   ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.ns.parent);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.ns.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.ns.line);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_namespace", k);
        } else if (kind == PIR_DBG_FUNC) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.func.name);
            else if (strcmp(k, "link") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_str(p, &rec.u.func.link);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.func.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.func.line);
            else if (strcmp(k, "type") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 4, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.func.type_id);
            else if (strcmp(k, "scope") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 5, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.func.scope);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_proc", k);
        } else if (kind == PIR_DBG_SCOPE) {
            if (strcmp(k, "parent") == 0)        ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.scope.parent);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.scope.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.scope.line);
            else if (strcmp(k, "col") == 0)      ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.scope.col);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_scope", k);
        } else if (kind == PIR_DBG_LOC) {
            if (strcmp(k, "file") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.loc.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.loc.line);
            else if (strcmp(k, "col") == 0)      ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.loc.col);
            else if (strcmp(k, "scope") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.loc.scope);
            else if (strcmp(k, "inlined_at") == 0) ok = mark_dbg_field(p, &seen_fields, 1u << 4, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.loc.inlined_at);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_loc", k);
        } else if (kind == PIR_DBG_BASE) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.base.name);
            else if (strcmp(k, "bits") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.base.bits);
            else if (strcmp(k, "enc") == 0) {
                if (!mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name)) return false;
                if (is_ident(p, "signed"))          { rec.u.base.enc = PIR_DBG_ENC_SIGNED; ok = true; advance_tok(p); }
                else if (is_ident(p, "unsigned"))   { rec.u.base.enc = PIR_DBG_ENC_UNSIGNED; ok = true; advance_tok(p); }
                else if (is_ident(p, "float"))      { rec.u.base.enc = PIR_DBG_ENC_FLOAT; ok = true; advance_tok(p); }
                else if (is_ident(p, "bool"))       { rec.u.base.enc = PIR_DBG_ENC_BOOL; ok = true; advance_tok(p); }
                else if (is_ident(p, "char"))       { rec.u.base.enc = PIR_DBG_ENC_CHAR; ok = true; advance_tok(p); }
                else if (is_ident(p, "utf"))        { rec.u.base.enc = PIR_DBG_ENC_UTF; ok = true; advance_tok(p); }
                else if (is_ident(p, "address"))    { rec.u.base.enc = PIR_DBG_ENC_ADDRESS; ok = true; advance_tok(p); }
                else pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown .dbg_base encoding");
            } else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_base", k);
        } else if (kind == PIR_DBG_DERIVED) {
            if (strcmp(k, "kind") == 0) {
                if (!mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name)) return false;
                if (is_ident(p, "ptr"))           { rec.u.derived.dkind = PIR_DBG_DER_PTR; ok = true; advance_tok(p); }
                else if (is_ident(p, "ref"))      { rec.u.derived.dkind = PIR_DBG_DER_REF; ok = true; advance_tok(p); }
                else if (is_ident(p, "const"))    { rec.u.derived.dkind = PIR_DBG_DER_CONST; ok = true; advance_tok(p); }
                else if (is_ident(p, "volatile")) { rec.u.derived.dkind = PIR_DBG_DER_VOLATILE; ok = true; advance_tok(p); }
                else if (is_ident(p, "restrict")) { rec.u.derived.dkind = PIR_DBG_DER_RESTRICT; ok = true; advance_tok(p); }
                else if (is_ident(p, "typedef"))  { rec.u.derived.dkind = PIR_DBG_DER_TYPEDEF; ok = true; advance_tok(p); }
                else pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown .dbg_derived kind");
            } else if (strcmp(k, "base") == 0) {
                if (!mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name)) return false;
                if (is_ident(p, "void")) { rec.u.derived.base = PIR_INVALID_ID; ok = true; advance_tok(p); }
                else ok = parse_dbg_ref(p, &rec.u.derived.base);
            } else if (strcmp(k, "name") == 0)   ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_str(p, &rec.u.derived.name);
            else if (strcmp(k, "bits") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.derived.bits);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_derived", k);
        } else if (kind == PIR_DBG_ARRAY) {
            if (strcmp(k, "elem") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.array.elem);
            else if (strcmp(k, "len") == 0)      { ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_u64(p, &rec.u.array.len); rec.u.array.has_len = ok; }
            else if (strcmp(k, "lower") == 0)    { ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_i64(p, &rec.u.array.lower); rec.u.array.has_lower = ok; }
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_array", k);
        } else if (kind == PIR_DBG_COMPOSITE) {
            if (strcmp(k, "kind") == 0) {
                if (!mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name)) return false;
                if (is_ident(p, "struct"))       { rec.u.composite.ckind = PIR_DBG_COMP_STRUCT; ok = true; advance_tok(p); }
                else if (is_ident(p, "union"))   { rec.u.composite.ckind = PIR_DBG_COMP_UNION; ok = true; advance_tok(p); }
                else if (is_ident(p, "class"))   { rec.u.composite.ckind = PIR_DBG_COMP_CLASS; ok = true; advance_tok(p); }
                else if (is_ident(p, "tuple"))   { rec.u.composite.ckind = PIR_DBG_COMP_TUPLE; ok = true; advance_tok(p); }
                else pir_diag_error(p->diag, p->cur.line, p->cur.col, "unknown .dbg_composite kind");
            } else if (strcmp(k, "name") == 0)   ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_str(p, &rec.u.composite.name);
            else if (strcmp(k, "bytes") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u64(p, &rec.u.composite.bytes);
            else if (strcmp(k, "align") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.composite.align);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 4, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.composite.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 5, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.composite.line);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_composite", k);
        } else if (kind == PIR_DBG_ENUM) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.en.name);
            else if (strcmp(k, "base") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.en.base);
            else if (strcmp(k, "bytes") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u64(p, &rec.u.en.bytes);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.en.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 4, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.en.line);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_enum", k);
        } else if (kind == PIR_DBG_SUBRANGE) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.subrange.name);
            else if (strcmp(k, "base") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.subrange.base);
            else if (strcmp(k, "lo") == 0)       ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_i64(p, &rec.u.subrange.lo);
            else if (strcmp(k, "hi") == 0)       ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_i64(p, &rec.u.subrange.hi);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_subrange", k);
        } else if (kind == PIR_DBG_FUNC_TYPE) {
            if (strcmp(k, "ret") == 0) {
                if (!mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name)) return false;
                if (is_ident(p, "void")) { rec.u.func_type.ret = PIR_INVALID_ID; ok = true; advance_tok(p); }
                else ok = parse_dbg_ref(p, &rec.u.func_type.ret);
            } else if (strcmp(k, "params") == 0) {
                if (!mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name)) return false;
                if (!expect_tok(p, TOK_LPAREN, "'('")) return false;
                PIR_VEC(PirDbgId) pv = { NULL, 0u, 0u };
                ok = true;
                if (p->cur.kind != TOK_RPAREN) {
                    do {
                        PirDbgId pid = PIR_INVALID_ID;
                        if (!parse_dbg_ref(p, &pid)) { ok = false; break; }
                        PIR_VEC_PUSH(&pv, pid);
                    } while (match_tok(p, TOK_COMMA));
                }
                if (ok && expect_tok(p, TOK_RPAREN, "')'")) {
                    if (pv.len > 0u) {
                        rec.u.func_type.param_count = pv.len;
                        rec.u.func_type.params = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirDbgId, pv.len);
                        memcpy(rec.u.func_type.params, pv.data, pv.len * sizeof(PirDbgId));
                    }
                } else {
                    ok = false;
                }
                PIR_VEC_FREE(&pv);
            } else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_proc_type", k);
        } else if (kind == PIR_DBG_GLOBAL) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.global.name);
            else if (strcmp(k, "type") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.global.type_id);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.global.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.global.line);
            else if (strcmp(k, "scope") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 4, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.global.scope);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_global", k);
        } else if (kind == PIR_DBG_VAR) {
            if (strcmp(k, "name") == 0)          ok = mark_dbg_field(p, &seen_fields, 1u << 0, fline, k, dir_name) && parse_dbg_str(p, &rec.u.var.name);
            else if (strcmp(k, "type") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 1, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.var.type_id);
            else if (strcmp(k, "file") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 2, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.var.file);
            else if (strcmp(k, "line") == 0)     ok = mark_dbg_field(p, &seen_fields, 1u << 3, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.var.line);
            else if (strcmp(k, "scope") == 0)    ok = mark_dbg_field(p, &seen_fields, 1u << 4, fline, k, dir_name) && parse_dbg_ref(p, &rec.u.var.scope);
            else if (strcmp(k, "arg") == 0)      ok = mark_dbg_field(p, &seen_fields, 1u << 5, fline, k, dir_name) && parse_dbg_u32(p, &rec.u.var.arg);
            else pir_diag_error(p->diag, fline, 0u, "unknown field '%s' in .dbg_var", k);
        }
        if (!ok) return false;
    }

    if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
        pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .%s directive", dir_name);
        return false;
    }

    if (kind == PIR_DBG_COMPOSITE) {
        skip_newlines(p);
        PIR_VEC(PirDbgMember) mv = { NULL, 0u, 0u };
        while (!is_directive(p, "enddbg") && p->cur.kind != TOK_EOF) {
            if (!is_directive(p, "dbg_member")) {
                PIR_VEC_FREE(&mv);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.dbg_member' or '.enddbg'");
                return false;
            }
            advance_tok(p);
            PirDbgMember mb;
            memset(&mb, 0, sizeof(mb));
            mb.type_id = PIR_INVALID_ID;
            uint32_t seen_m = 0u;
            do {
                if (p->cur.kind != TOK_IDENT || !p->cur.text) {
                    PIR_VEC_FREE(&mv);
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected member field name");
                    return false;
                }
                const char *mk = p->cur.text;
                uint32_t mline = p->cur.line;
                advance_tok(p);
                if (!expect_tok(p, TOK_EQ, "'='")) { PIR_VEC_FREE(&mv); return false; }
                bool ok = false;
                if (strcmp(mk, "name") == 0)            ok = mark_dbg_field(p, &seen_m, 1u << 0, mline, mk, "dbg_member") && parse_dbg_str(p, &mb.name);
                else if (strcmp(mk, "type") == 0)       ok = mark_dbg_field(p, &seen_m, 1u << 1, mline, mk, "dbg_member") && parse_dbg_ref(p, &mb.type_id);
                else if (strcmp(mk, "offset") == 0)     ok = mark_dbg_field(p, &seen_m, 1u << 2, mline, mk, "dbg_member") && parse_dbg_u64(p, &mb.offset);
                else if (strcmp(mk, "bit_offset") == 0) { ok = mark_dbg_field(p, &seen_m, 1u << 3, mline, mk, "dbg_member") && parse_dbg_u32(p, &mb.bit_offset); mb.has_bitfield = true; }
                else if (strcmp(mk, "bit_size") == 0)   { ok = mark_dbg_field(p, &seen_m, 1u << 4, mline, mk, "dbg_member") && parse_dbg_u32(p, &mb.bit_size); mb.has_bitfield = true; }
                else pir_diag_error(p->diag, mline, 0u, "unknown member field '%s'", mk);
                if (!ok) { PIR_VEC_FREE(&mv); return false; }
            } while (match_tok(p, TOK_COMMA));
            if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                PIR_VEC_FREE(&mv);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .dbg_member");
                return false;
            }
            PIR_VEC_PUSH(&mv, mb);
            skip_newlines(p);
        }
        if (!is_directive(p, "enddbg")) {
            PIR_VEC_FREE(&mv);
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.enddbg'");
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            PIR_VEC_FREE(&mv);
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .enddbg");
            return false;
        }
        if (mv.len > 0u) {
            rec.u.composite.member_count = mv.len;
            rec.u.composite.members = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirDbgMember, mv.len);
            memcpy(rec.u.composite.members, mv.data, mv.len * sizeof(PirDbgMember));
        }
        PIR_VEC_FREE(&mv);
    } else if (kind == PIR_DBG_ENUM) {
        skip_newlines(p);
        PIR_VEC(PirDbgVariant) vv = { NULL, 0u, 0u };
        while (!is_directive(p, "enddbg") && p->cur.kind != TOK_EOF) {
            if (!is_directive(p, "dbg_variant")) {
                PIR_VEC_FREE(&vv);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.dbg_variant' or '.enddbg'");
                return false;
            }
            advance_tok(p);
            PirDbgVariant vr;
            memset(&vr, 0, sizeof(vr));
            vr.type_id = PIR_INVALID_ID;
            uint32_t seen_v = 0u;
            do {
                if (p->cur.kind != TOK_IDENT || !p->cur.text) {
                    PIR_VEC_FREE(&vv);
                    pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected variant field name");
                    return false;
                }
                const char *vk = p->cur.text;
                uint32_t vline = p->cur.line;
                advance_tok(p);
                if (!expect_tok(p, TOK_EQ, "'='")) { PIR_VEC_FREE(&vv); return false; }
                bool ok = false;
                if (strcmp(vk, "name") == 0)        ok = mark_dbg_field(p, &seen_v, 1u << 0, vline, vk, "dbg_variant") && parse_dbg_str(p, &vr.name);
                else if (strcmp(vk, "value") == 0)  ok = mark_dbg_field(p, &seen_v, 1u << 1, vline, vk, "dbg_variant") && parse_dbg_i64(p, &vr.value);
                else if (strcmp(vk, "disc") == 0)   { ok = mark_dbg_field(p, &seen_v, 1u << 1, vline, vk, "dbg_variant") && parse_dbg_i64(p, &vr.value); vr.is_tagged = true; }
                else if (strcmp(vk, "type") == 0)   { ok = mark_dbg_field(p, &seen_v, 1u << 2, vline, vk, "dbg_variant") && parse_dbg_ref(p, &vr.type_id); vr.is_tagged = true; }
                else if (strcmp(vk, "offset") == 0) { ok = mark_dbg_field(p, &seen_v, 1u << 3, vline, vk, "dbg_variant") && parse_dbg_u64(p, &vr.offset); vr.is_tagged = true; }
                else pir_diag_error(p->diag, vline, 0u, "unknown variant field '%s'", vk);
                if (!ok) { PIR_VEC_FREE(&vv); return false; }
            } while (match_tok(p, TOK_COMMA));
            if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
                PIR_VEC_FREE(&vv);
                pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .dbg_variant");
                return false;
            }
            PIR_VEC_PUSH(&vv, vr);
            skip_newlines(p);
        }
        if (!is_directive(p, "enddbg")) {
            PIR_VEC_FREE(&vv);
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected '.enddbg'");
            return false;
        }
        advance_tok(p);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_EOF) {
            PIR_VEC_FREE(&vv);
            pir_diag_error(p->diag, p->cur.line, p->cur.col, "expected newline after .enddbg");
            return false;
        }
        if (vv.len > 0u) {
            rec.u.en.variant_count = vv.len;
            rec.u.en.variants = PIR_ARENA_NEW_ARRAY(&p->mod->arena, PirDbgVariant, vv.len);
            memcpy(rec.u.en.variants, vv.data, vv.len * sizeof(PirDbgVariant));
        }
        PIR_VEC_FREE(&vv);
    }

    p->mod->dbg_recs.data[id] = rec;
    return true;
}

bool pir_parse_module(const char *src, size_t len, const char *filename,
                      PirModule *mod, PirDiag *diag) {
    (void)filename;
    Parser p;
    memset(&p, 0, sizeof(p));
    p.mod  = mod;
    p.diag = diag;
    pir_lexer_init(&p.lex, src, len, &mod->arena, diag);
    advance_tok(&p);
    skip_newlines(&p);

    /* Optional leading `.target "<triple>"`. */
    if (is_directive(&p, "target")) {
        advance_tok(&p);
        if (p.cur.kind != TOK_STRING || token_has_nul(&p.cur) || token_has_newline(&p.cur)) {
            pir_diag_error(diag, p.cur.line, p.cur.col, "expected target triple string");
            goto done;
        }
        mod->target_triple = p.cur.text;
        advance_tok(&p);
        if (p.cur.kind != TOK_NEWLINE && p.cur.kind != TOK_EOF) {
            pir_diag_error(diag, p.cur.line, p.cur.col, "expected newline after .target directive");
            goto done;
        }
        skip_newlines(&p);
    }

    while (p.cur.kind != TOK_EOF && !pir_diag_has_errors(diag)) {
        if (is_directive(&p, "file")) {
            advance_tok(&p);
            if (p.cur.kind != TOK_INT || p.cur.int_neg || p.cur.int_hi != 0u ||
                p.cur.int_lo > UINT32_MAX) {
                pir_diag_error(diag, p.cur.line, p.cur.col, "expected 32-bit file id integer");
                break;
            }
            PirFileDecl fd;
            fd.id = (uint32_t)p.cur.int_lo;
            advance_tok(&p);
            if (!expect_tok(&p, TOK_COMMA, "','")) break;
            if (p.cur.kind != TOK_STRING || token_has_nul(&p.cur) || token_has_newline(&p.cur)) {
                pir_diag_error(diag, p.cur.line, p.cur.col, "expected valid file path string");
                break;
            }
            fd.path = p.cur.text;
            advance_tok(&p);
            if (p.cur.kind != TOK_NEWLINE && p.cur.kind != TOK_EOF) {
                pir_diag_error(diag, p.cur.line, p.cur.col, "expected newline after .file directive");
                break;
            }
            PIR_VEC_PUSH(&mod->files, fd);
        } else if (is_directive(&p, "type")) {
            if (!parse_type_decl(&p)) break;
        } else if (is_directive(&p, "sig")) {
            if (!parse_sig_decl(&p)) break;
        } else if (is_directive(&p, "rodata")) {
            if (!parse_data_decl(&p, PIR_GSEG_RODATA)) break;
        } else if (is_directive(&p, "data")) {
            if (!parse_data_decl(&p, PIR_GSEG_DATA)) break;
        } else if (is_directive(&p, "tls")) {
            if (!parse_data_decl(&p, PIR_GSEG_TLS)) break;
        } else if (is_directive(&p, "alias")) {
            if (!parse_alias_decl(&p)) break;
        } else if (is_directive(&p, "asm")) {
            advance_tok(&p);
            if (p.cur.kind != TOK_STRING || token_has_nul(&p.cur)) {
                pir_diag_error(diag, p.cur.line, p.cur.col, "expected assembly string after '.asm'");
                break;
            }
            PIR_VEC_PUSH(&mod->module_asms, p.cur.text);
            advance_tok(&p);
            if (p.cur.kind != TOK_NEWLINE && p.cur.kind != TOK_EOF) {
                pir_diag_error(diag, p.cur.line, p.cur.col, "expected newline after .asm directive");
                break;
            }
        } else if (is_directive(&p, "proc")) {
            if (!parse_proc_decl(&p)) break;
        } else if (p.cur.kind == TOK_DOT_IDENT && !p.cur.attached &&
                   p.cur.text && strncmp(p.cur.text, "dbg_", 4) == 0) {
            if (!parse_dbg_decl(&p)) break;
        } else {
            pir_diag_error(diag, p.cur.line, p.cur.col, "unexpected top-level token");
            break;
        }
        skip_newlines(&p);
    }

    if (!pir_diag_has_errors(diag)) {
        resolve_module(&p);
    }

done:
    free(p.agg_defined);
    free(p.val_ht_head);
    free(p.val_ht_next);
    pir_symset_destroy(&p.blk_syms);
    pir_symmap_destroy(&p.dbg_map);
    PIR_VEC_FREE(&p.pending_targets);
    PIR_VEC_FREE(&p.pending_vals);
    PIR_VEC_FREE(&p.pending_sigs);
    return !pir_diag_has_errors(diag);
}
