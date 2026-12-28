/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "common/symset.h"
#include "ir/verify.h"
#include "lower/lower.h"
#include "target/target.h"

static const char *pir_mod_resolve_alias_name_ex(const PirModule *mod, const char *name,
                                                 bool follow_weak) {
    if (!mod || !name || mod->aliases.len == 0u) return name;
    const char *cur = name;
    for (uint32_t step = 0u; step < mod->aliases.len; ++step) {
        bool found = false;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            const PirAlias *al = &mod->aliases.data[i];
            if (al->name && al->target && strcmp(al->name, cur) == 0) {
                if (!follow_weak && al->linkage == PIR_LINK_WEAK) return cur;
                cur = al->target;
                found = true;
                break;
            }
        }
        if (!found) break;
    }
    return cur;
}

const char *pir_mod_resolve_alias_name(const PirModule *mod, const char *name) {
    return pir_mod_resolve_alias_name_ex(mod, name, false);
}

static uint32_t pir_mod_find_global_by_name_ex(const PirModule *mod, const char *name,
                                               uint32_t hint_id, bool follow_weak,
                                               const char **canon_out) {
    const char *canon = pir_mod_resolve_alias_name_ex(mod, name, follow_weak);
    if (canon_out) *canon_out = canon;
    if (!mod || !canon) return PIR_INVALID_ID;
    if (hint_id < mod->globals.len) {
        const PirGlobal *g = &mod->globals.data[hint_id];
        if (g->name && strcmp(g->name, canon) == 0) {
            return hint_id;
        }
    }
    uint32_t fallback = PIR_INVALID_ID;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->name && strcmp(g->name, canon) == 0) {
            if (g->linkage != PIR_LINK_EXTERN) return i;
            if (fallback == PIR_INVALID_ID) fallback = i;
        }
    }
    return fallback;
}

uint32_t pir_mod_find_global_by_name(const PirModule *mod, const char *name,
                                     uint32_t hint_id, const char **canon_out) {
    return pir_mod_find_global_by_name_ex(mod, name, hint_id, false, canon_out);
}

uint32_t pir_mod_find_global(const PirModule *mod, const PirOperand *sym_op) {
    if (!mod || !sym_op || sym_op->kind != PIR_OPER_SYM ||
        sym_op->u.sym.is_func || !sym_op->u.sym.name) {
        return PIR_INVALID_ID;
    }
    return pir_mod_find_global_by_name_ex(mod, sym_op->u.sym.name, sym_op->u.sym.id, false, NULL);
}

uint16_t pir_mod_global_addrspace(const PirModule *mod, const PirOperand *sym_op) {
    if (!mod || !sym_op || sym_op->kind != PIR_OPER_SYM ||
        sym_op->u.sym.is_func || !sym_op->u.sym.name) {
        return 0u;
    }
    uint32_t gid = pir_mod_find_global_by_name_ex(mod, sym_op->u.sym.name, sym_op->u.sym.id, true, NULL);
    return (gid != PIR_INVALID_ID) ? mod->globals.data[gid].addrspace : 0u;
}

bool pir_op_is_tls_sym(const PirModule *mod, const PirOperand *op) {
    if (!mod || !op || op->kind != PIR_OPER_SYM || op->u.sym.is_func || !op->u.sym.name) {
        return false;
    }
    uint32_t gid = pir_mod_find_global_by_name_ex(mod, op->u.sym.name, op->u.sym.id, true, NULL);
    return gid != PIR_INVALID_ID && mod->globals.data[gid].seg == PIR_GSEG_TLS;
}

static bool pir_call_is_pure_libm_math(const PirModule *mod, const PirFunction *fn,
                                       const PirInst *ins, uint32_t cattrs,
                                       PirCabiRetKind cret) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->unwind_lpad_id != 0u ||
        cret != PIR_CABI_RET_NONE ||
        (cattrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
        return false;
    }
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
        return false;
    }
    if (ins->operand_count < 2u || ins->operand_count > 4u ||
        ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
        !ins->operands[0].u.sym.name || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    if (ins->ty.kind != PIR_TYPE_SCALAR ||
        (ins->ty.u.scalar != PIR_SCALAR_F32 && ins->ty.u.scalar != PIR_SCALAR_F64)) {
        return false;
    }
    uint32_t nargs = ins->operand_count - 1u;
    if (ins->sig_id < mod->sigs.len) {
        const PirSigDef *sd = &mod->sigs.data[ins->sig_id];
        if (sd->cc != PIR_CC_C || sd->is_variadic || sd->param_count != nargs ||
            sd->cabi_ret.kind != PIR_CABI_RET_NONE ||
            (sd->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
            return false;
        }
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi != PIR_INVALID_ID) {
        const PirFunction *cf = &mod->funcs.data[fi];
        if (cf->is_defined || cf->is_weak_extern || cf->cc != PIR_CC_C ||
            cf->is_variadic || cf->param_count != nargs ||
            cf->cabi_ret.kind != PIR_CABI_RET_NONE ||
            (cf->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
            return false;
        }
    }
    const char *name = (fi != PIR_INVALID_ID && mod->funcs.data[fi].name)
                       ? mod->funcs.data[fi].name
                       : ins->operands[0].u.sym.name;
    if (!name || name[0] == '\0') return false;

    /* no_errno == true: functions guaranteed never to set errno on any C99/POSIX platform.
     * no_errno == false: domain/range-erroring math functions; pure-hoistable only on
     * macOS/Darwin (where libm never sets errno, matching Apple Clang default). */
    static const struct { const char *name; uint8_t nargs; bool no_errno; } libm_tbl[] = {
        { "fabs",      1u, true  }, { "copysign",  2u, true  },
        { "floor",     1u, true  }, { "ceil",      1u, true  },
        { "trunc",     1u, true  }, { "round",     1u, true  },
        { "rint",      1u, true  }, { "nearbyint", 1u, true  },
        { "cbrt",      1u, true  },
        { "sin",       1u, false }, { "cos",       1u, false },
        { "tan",       1u, false }, { "asin",      1u, false },
        { "acos",      1u, false }, { "atan",      1u, false },
        { "atan2",     2u, false }, { "sinh",      1u, false },
        { "cosh",      1u, false }, { "tanh",      1u, false },
        { "exp",       1u, false }, { "exp2",      1u, false },
        { "expm1",     1u, false }, { "log",       1u, false },
        { "log2",      1u, false }, { "log10",     1u, false },
        { "pow",       2u, false }, { "sqrt",      1u, false },
        { "hypot",     2u, false }, { "fma",       3u, false },
        { "erf",       1u, false }, { "erfc",      1u, false }
    };

    size_t nlen = strlen(name);
    PirScalarType want_scalar = PIR_SCALAR_VOID;
    bool no_errno = false;
    for (size_t i = 0u; i < sizeof(libm_tbl) / sizeof(libm_tbl[0]); ++i) {
        if ((uint32_t)libm_tbl[i].nargs != nargs) continue;
        size_t blen = strlen(libm_tbl[i].name);
        if (nlen == blen && memcmp(name, libm_tbl[i].name, blen) == 0) {
            want_scalar = PIR_SCALAR_F64;
            no_errno = libm_tbl[i].no_errno;
            break;
        }
        if (nlen == blen + 1u && name[blen] == 'f' &&
            memcmp(name, libm_tbl[i].name, blen) == 0) {
            want_scalar = PIR_SCALAR_F32;
            no_errno = libm_tbl[i].no_errno;
            break;
        }
    }
    if (want_scalar == PIR_SCALAR_VOID || ins->ty.u.scalar != want_scalar) {
        return false;
    }
    if (!no_errno) {
        const char *tr = mod->target_triple;
        bool is_darwin = (tr != NULL &&
                          (strstr(tr, "darwin") != NULL || strstr(tr, "macos") != NULL));
        if (!is_darwin) return false;
    }

    PirType want_ty = pir_type_scalar(want_scalar);
    if (fi != PIR_INVALID_ID) {
        const PirFunction *cf = &mod->funcs.data[fi];
        if (!pir_type_eq(cf->ret_type, want_ty)) return false;
        for (uint32_t k = 0u; k < nargs; ++k) {
            if (!pir_type_eq(cf->params[k].type, want_ty)) return false;
        }
    }
    for (uint32_t k = 1u; k < ins->operand_count; ++k) {
        const PirOperand *arg = &ins->operands[k];
        if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u) {
            return false;
        }
        PirType aty = (arg->kind == PIR_OPER_VAL && fn && arg->u.val < fn->values.len)
                      ? fn->values.data[arg->u.val].type
                      : arg->type;
        if (!pir_type_eq(aty, want_ty)) {
            return false;
        }
    }
    return true;
}

static bool pir_call_is_pure_soft_float(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->unwind_lpad_id != 0u) {
        return false;
    }
    if (ins->results[0] == PIR_INVALID_ID) {
        return false;
    }
    if (ins->operand_count < 2u ||
        ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
        !ins->operands[0].u.sym.name || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    uint32_t nargs = ins->operand_count - 1u;
    if (ins->sig_id < mod->sigs.len) {
        const PirSigDef *sd = &mod->sigs.data[ins->sig_id];
        if (sd->cc != PIR_CC_C || sd->is_variadic || sd->param_count != nargs ||
            sd->cabi_ret.kind != PIR_CABI_RET_NONE ||
            (sd->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
            return false;
        }
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID) {
        return false;
    }
    const PirFunction *cf = &mod->funcs.data[fi];
    if (cf->is_defined || cf->is_weak_extern || cf->cc != PIR_CC_C ||
        cf->is_variadic || cf->param_count != nargs ||
        cf->cabi_ret.kind != PIR_CABI_RET_NONE ||
        (cf->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u ||
        !cf->name || cf->name[0] != '_' || cf->name[1] != '_') {
        return false;
    }
    uint32_t rcnt = pir_fn_ret_count(cf);
    if (rcnt == 0u) {
        return false;
    }
    for (uint32_t r = 0u; r < rcnt; ++r) {
        PirType rty = pir_fn_ret_type(cf, r);
        if (rty.kind != PIR_TYPE_SCALAR || rty.u.scalar == PIR_SCALAR_PTR ||
            rty.u.scalar == PIR_SCALAR_VOID || rty.u.scalar == PIR_SCALAR_VALIST) {
            return false;
        }
    }
    for (uint32_t k = 0u; k < nargs; ++k) {
        PirType pty = cf->params[k].type;
        if (cf->params[k].abi_kind != PIR_PARAM_NORMAL ||
            pty.kind != PIR_TYPE_SCALAR || pty.u.scalar == PIR_SCALAR_PTR ||
            pty.u.scalar == PIR_SCALAR_VOID || pty.u.scalar == PIR_SCALAR_VALIST) {
            return false;
        }
        const PirOperand *arg = &ins->operands[1u + k];
        if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u) {
            return false;
        }
    }

    static const char *const soft_fp_tbl[] = {
        "__addsf3", "__adddf3", "__subsf3", "__subdf3",
        "__mulsf3", "__muldf3", "__divsf3", "__divdf3",
        "__extendsfdf2", "__truncdfsf2",
        "__floatsisf", "__floatsidf", "__floatunsisf", "__floatunsidf",
        "__floatdisf", "__floatdidf", "__floatundisf", "__floatundidf",
        "__fixsfsi", "__fixdfsi", "__fixunssfsi", "__fixunsdfsi",
        "__fixsfdi", "__fixdfdi", "__fixunssfdi", "__fixunsdfdi",
        "__pir_fcmp_sf", "__pir_fcmp_df"
    };
    for (size_t i = 0u; i < sizeof(soft_fp_tbl) / sizeof(soft_fp_tbl[0]); ++i) {
        if (strcmp(cf->name, soft_fp_tbl[i]) == 0) {
            return true;
        }
    }
    return false;
}

uint32_t pir_inst_effects(const PirModule *mod, const PirFunction *fn, const PirInst *ins) {
    if (!ins) return PIR_EFF_NONE;
    uint32_t eff = PIR_EFF_NONE;

    uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    uint32_t ub_flags   = trap_flags | PIR_FLAG_UNSAFE | PIR_FLAG_UNSAFE_S |
                          PIR_FLAG_UNSAFE_U | PIR_FLAG_NONZERO;
    if ((ins->flags & trap_flags) != 0u) eff |= PIR_EFF_MAY_TRAP;
    if ((ins->flags & ub_flags) != 0u)   eff |= PIR_EFF_HAS_UB_FLAG;

    bool pure_flags_ok = ((ins->flags & (trap_flags | PIR_FLAG_UNSAFE |
                                         PIR_FLAG_NONZERO | PIR_FLAG_VOLATILE)) == 0u);
    if (pure_flags_ok && (ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) != 0u &&
        ins->op != PIR_OP_ADD && ins->op != PIR_OP_SUB && ins->op != PIR_OP_MUL) {
        pure_flags_ok = false;
    }
    /* Any instruction referencing a TLS symbol operand materializes a TLV thunk call,
     * which clobbers caller-saved state; only weak extern TLS symbols may be undefined
     * and trap when resolved. */
    for (uint32_t i = 0u; i < ins->operand_count; ++i) {
        if (pir_op_is_tls_sym(mod, &ins->operands[i])) {
            uint32_t gid = pir_mod_find_global_by_name_ex(mod, ins->operands[i].u.sym.name,
                                                          ins->operands[i].u.sym.id, true, NULL);
            eff |= PIR_EFF_REAL_CALL;
            if (gid == PIR_INVALID_ID || mod->globals.data[gid].is_weak_extern) {
                eff |= PIR_EFF_MAY_TRAP;
            }
            pure_flags_ok = false;
            break;
        }
    }

    switch (ins->op) {
        case PIR_OP_CONST:
        case PIR_OP_COPY:
        case PIR_OP_ADDR:
            if (pure_flags_ok) {
                eff |= PIR_EFF_PURE_HOISTABLE;
            }
            break;

        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP: case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
        case PIR_OP_BITCAST: case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: case PIR_OP_ADDRSPACECAST:
        case PIR_OP_PTR_ADD: case PIR_OP_SPLAT: case PIR_OP_EXTRACT:
        case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
            if (pure_flags_ok) eff |= PIR_EFF_PURE_HOISTABLE;
            break;

        case PIR_OP_SELECT:
            if (pure_flags_ok && ins->ty.kind == PIR_TYPE_SCALAR && ins->operand_count == 3u &&
                pir_operand_is_proven_bool_i8(fn, ins->operands[0])) {
                eff |= PIR_EFF_PURE_HOISTABLE;
            }
            break;

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI:
            if ((ins->flags & PIR_FLAG_TRAP) != 0u) {
                eff |= PIR_EFF_MAY_TRAP;
            } else if ((ins->flags & PIR_FLAG_UNSAFE) == 0u) {
                /* Default (flagless) saturates cleanly without trapping or UB. */
                if (pure_flags_ok) eff |= PIR_EFF_PURE_HOISTABLE;
            }
            break;

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            if ((ins->flags & PIR_FLAG_UNSAFE) == 0u) eff |= PIR_EFF_MAY_TRAP;
            break;

        case PIR_OP_ALLOCA:
        case PIR_OP_ALLOCA_PTR:
        case PIR_OP_STACKSAVE:
        case PIR_OP_FIELD_PTR:
        case PIR_OP_ELEM_PTR:
            break;

        case PIR_OP_ALLOCA_DYN:
            eff |= PIR_EFF_MAY_WRITE_MEM;
            break;

        case PIR_OP_STACKRESTORE:
            eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_LOAD:
            eff |= PIR_EFF_MAY_READ_MEM;
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MEM_BARRIER;
            }
            break;

        case PIR_OP_STORE:
            eff |= PIR_EFF_MAY_WRITE_MEM;
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MEM_BARRIER;
            }
            break;

        case PIR_OP_MEMCPY:
        case PIR_OP_MEMMOVE:
            eff |= PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_MEMSET:
            eff |= PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_ATOMIC_LOAD:
            eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_ATOMIC_STORE:
            eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_ATOMIC_RMW:
        case PIR_OP_ATOMIC_CMPXCHG:
        case PIR_OP_FENCE:
            eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM |
                   PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_VA_START:
        case PIR_OP_VA_END:
            eff |= PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_VA_ARG:
        case PIR_OP_VA_ARG_BUF:
        case PIR_OP_VA_COPY:
            eff |= PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT: {
            uint32_t cattrs = 0u;
            PirCabiRetKind cret = PIR_CABI_RET_NONE;
            if (ins->sig_id < mod->sigs.len) {
                cattrs = mod->sigs.data[ins->sig_id].attrs;
                cret   = mod->sigs.data[ins->sig_id].cabi_ret.kind;
            } else if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                       ins->operands[0].kind == PIR_OPER_SYM) {
                uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
                if (fi != PIR_INVALID_ID) {
                    cattrs = mod->funcs.data[fi].attrs;
                    cret   = mod->funcs.data[fi].cabi_ret.kind;
                }
            }
            if (pure_flags_ok &&
                (pir_call_is_pure_libm_math(mod, fn, ins, cattrs, cret) ||
                 pir_call_is_pure_soft_float(mod, ins))) {
                /* Pure external libm math or soft-FP runtime helper call: read-none and
                 * hoistable/CSE-able while preserving PIR_EFF_REAL_CALL for call-pressure passes. */
                eff |= PIR_EFF_PURE_HOISTABLE | PIR_EFF_REAL_CALL;
            } else if ((cattrs & PIR_FATTR_READONLY) != 0u &&
                       (cattrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) == 0u &&
                       cret == PIR_CABI_RET_NONE) {
                /* readonly + nounwind still allows deterministic traps (trap/trap_if/div0)
                 * and non-termination; preserve PIR_EFF_MAY_TRAP so DCE never deletes calls,
                 * while omitting WRITE_MEM/MEM_BARRIER to enable read-only memory optimizations. */
                eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_REAL_CALL;
            } else {
                eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM |
                       PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL;
            }
            break;
        }

        case PIR_OP_INVOKE:
        case PIR_OP_INVOKE_INDIRECT:
            eff |= PIR_EFF_CONTROL_FLOW | PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                   PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL;
            break;

        case PIR_OP_RESUME:
            eff |= PIR_EFF_CONTROL_FLOW | PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                   PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER;
            break;

        case PIR_OP_TRAP_IF:
            eff |= PIR_EFF_MAY_TRAP;
            break;

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            /* Strict non-semantic invariant: zero side effects, never blocks opt passes. */
            break;

        case PIR_OP_TAILCALL:
        case PIR_OP_TAILCALL_INDIRECT:
            eff |= PIR_EFF_CONTROL_FLOW | PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                   PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL;
            break;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            eff |= PIR_EFF_CONTROL_FLOW | PIR_EFF_MAY_TRAP;
            break;

        case PIR_OP_JMP:
        case PIR_OP_BR:
        case PIR_OP_SWITCH:
        case PIR_OP_RET:
            eff |= PIR_EFF_CONTROL_FLOW;
            break;
    }
    return eff;
}

PirStdlibMemKind pir_call_stdlib_mem_kind(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->operand_count != 4u ||
        ins->sig_id != PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
        return PIR_STDLIB_MEM_NONE;
    }
    if (ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
        ins->operands[0].u.sym.offset != 0 || ins->operands[0].u.sym.id >= mod->funcs.len) {
        return PIR_STDLIB_MEM_NONE;
    }
    const PirFunction *callee = &mod->funcs.data[ins->operands[0].u.sym.id];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || callee->param_count != 3u || !callee->name ||
        callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return PIR_STDLIB_MEM_NONE;
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (callee->params[i].abi_kind != PIR_PARAM_NORMAL) return PIR_STDLIB_MEM_NONE;
    }
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    if (!pir_type_eq(callee->params[0].type, ptr_ty) ||
        pir_scalar_int_bits(callee->params[2].type) == 0u) {
        return PIR_STDLIB_MEM_NONE;
    }
    uint32_t ret_cnt = pir_fn_ret_count(callee);
    if (strcmp(callee->name, "memcpy") == 0 || strcmp(callee->name, "memmove") == 0) {
        if (pir_type_eq(callee->params[1].type, ptr_ty) &&
            (ret_cnt == 0u || (ret_cnt == 1u && pir_type_eq(callee->ret_type, ptr_ty)))) {
            return (callee->name[3] == 'c') ? PIR_STDLIB_MEM_MEMCPY : PIR_STDLIB_MEM_MEMMOVE;
        }
        return PIR_STDLIB_MEM_NONE;
    }
    if (strcmp(callee->name, "memset") == 0) {
        if (pir_scalar_int_bits(callee->params[1].type) > 0u &&
            (ret_cnt == 0u || (ret_cnt == 1u && pir_type_eq(callee->ret_type, ptr_ty)))) {
            return PIR_STDLIB_MEM_MEMSET;
        }
        return PIR_STDLIB_MEM_NONE;
    }
    if (strcmp(callee->name, "memcmp") == 0) {
        if (pir_type_eq(callee->params[1].type, ptr_ty) &&
            ret_cnt == 1u && pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_I32))) {
            return PIR_STDLIB_MEM_MEMCMP;
        }
        return PIR_STDLIB_MEM_NONE;
    }
    return PIR_STDLIB_MEM_NONE;
}

bool pir_is_returns_twice_name(const char *cn) {
    if (!cn) return false;
    return strcmp(cn, "__pir_setjmp") == 0 || strcmp(cn, "setjmp") == 0 ||
           strcmp(cn, "_setjmp") == 0 || strcmp(cn, "sigsetjmp") == 0 ||
           strcmp(cn, "__sigsetjmp") == 0 || strcmp(cn, "__setjmp") == 0 ||
           strcmp(cn, "vfork") == 0 || strcmp(cn, "getcontext") == 0 ||
           strcmp(cn, "savectx") == 0;
}

static uint32_t pir_mod_find_func_ex(const PirModule *mod, const PirOperand *sym_op,
                                     bool follow_weak) {
    if (!mod || !sym_op || sym_op->kind != PIR_OPER_SYM || !sym_op->u.sym.name) {
        return PIR_INVALID_ID;
    }
    const char *canon = pir_mod_resolve_alias_name_ex(mod, sym_op->u.sym.name, follow_weak);
    if (sym_op->u.sym.is_func && sym_op->u.sym.id < mod->funcs.len) {
        const PirFunction *f = &mod->funcs.data[sym_op->u.sym.id];
        if (f->name && strcmp(f->name, canon) == 0) {
            return sym_op->u.sym.id;
        }
    }
    uint32_t fallback = PIR_INVALID_ID;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (f->name && strcmp(f->name, canon) == 0) {
            if (f->is_defined) return i;
            if (fallback == PIR_INVALID_ID) fallback = i;
        }
    }
    return fallback;
}

uint32_t pir_mod_find_func(const PirModule *mod, const PirOperand *sym_op) {
    return pir_mod_find_func_ex(mod, sym_op, false);
}

bool pir_call_is_returns_twice(const PirModule *mod, const PirInst *ins) {
    if (!ins) return false;
    if (ins->op != PIR_OP_CALL && ins->op != PIR_OP_CALL_INDIRECT &&
        ins->op != PIR_OP_INVOKE && ins->op != PIR_OP_INVOKE_INDIRECT &&
        ins->op != PIR_OP_TAILCALL && ins->op != PIR_OP_TAILCALL_INDIRECT) {
        return false;
    }
    if (mod && ins->sig_id < mod->sigs.len &&
        (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return true;
    }
    if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_TAILCALL) &&
        ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
        if (pir_is_returns_twice_name(ins->operands[0].u.sym.name)) return true;
        if (mod) {
            const char *canon = pir_mod_resolve_alias_name_ex(mod, ins->operands[0].u.sym.name, true);
            if (canon != ins->operands[0].u.sym.name && pir_is_returns_twice_name(canon)) {
                return true;
            }
        }
        uint32_t fi = pir_mod_find_func_ex(mod, &ins->operands[0], true);
        if (fi != PIR_INVALID_ID && (mod->funcs.data[fi].attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
            return true;
        }
    }
    return false;
}

bool pir_fn_has_returns_twice(const PirModule *mod, const PirFunction *fn) {
    if (!fn) return false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_call_is_returns_twice(mod, ins)) {
                return true;
            }
        }
    }
    return false;
}

bool pir_op_const_int_op(const PirFunction *fn, PirOperand op, PirOperand *imm_out) {
    for (uint32_t depth = 0u; depth < 16u && op.kind == PIR_OPER_VAL; ++depth) {
        if (!fn || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op != PIR_OP_CONST && d->op != PIR_OP_COPY) || d->operand_count != 1u) return false;
        op = d->operands[0];
    }
    if (op.kind != PIR_OPER_IMM_INT) return false;
    if (imm_out) *imm_out = op;
    return true;
}

bool pir_op_const_int(const PirFunction *fn, PirOperand op, uint64_t *out) {
    PirOperand imm;
    if (!pir_op_const_int_op(fn, op, &imm)) return false;
    if (out) {
        *out = imm.u.imm_int.is_negative ? (UINT64_C(0) - imm.u.imm_int.lo) : imm.u.imm_int.lo;
    }
    return true;
}

bool pir_op_const_i64(const PirFunction *fn, PirOperand op, int64_t *out) {
    PirOperand imm;
    if (!pir_op_const_int_op(fn, op, &imm) || imm.u.imm_int.hi != 0u) return false;
    if (out) {
        uint64_t v = imm.u.imm_int.is_negative ? (UINT64_C(0) - imm.u.imm_int.lo) : imm.u.imm_int.lo;
        uint32_t bits = pir_scalar_int_bits(imm.type);
        *out = (bits > 0u) ? pir_sext_bits(v, bits) : (int64_t)v;
    }
    return true;
}

void pir_init_materialize_inst(PirModule *mod, PirInst *dst, PirType ty, PirOperand op) {
    dst->ty            = ty;
    dst->flags         = PIR_FLAG_NONE;
    dst->align         = 0u;
    dst->operands      = pir_alloc_ops(mod, 1u);
    dst->operand_count = 1u;
    if (op.kind == PIR_OPER_VAL) {
        dst->op          = PIR_OP_COPY;
        dst->operands[0] = op;
        pir_op_strip_call_meta(&dst->operands[0]);
        dst->operands[0].has_explicit_type = false;
        dst->operands[0].type = ty;
    } else if (ty.kind == PIR_TYPE_VECTOR) {
        PirType ety = pir_type_scalar(pir_vec_elem_scalar(ty.u.vec));
        dst->op = PIR_OP_SPLAT;
        if (op.kind == PIR_OPER_UNDEF) {
            memset(&dst->operands[0], 0, sizeof(dst->operands[0]));
            dst->operands[0].kind = PIR_OPER_UNDEF;
            dst->operands[0].type = ety;
        } else {
            dst->operands[0] = op;
            pir_op_strip_call_meta(&dst->operands[0]);
            dst->operands[0].has_explicit_type = false;
            dst->operands[0].type = ety;
        }
    } else {
        PirOpcode cop = (op.kind == PIR_OPER_SYM) ? PIR_OP_ADDR : PIR_OP_CONST;
        dst->op          = cop;
        dst->operands[0] = op;
        pir_op_strip_call_meta(&dst->operands[0]);
        dst->operands[0].has_explicit_type = false;
        if (cop == PIR_OP_CONST) {
            dst->operands[0].type = ty;
        }
    }
}

PirValueId pir_emit_materialize_op(PirModule *mod, PirFunction *fn,
                                   PirBlockId bid, PirInstIdVec *out_insts,
                                   PirValueId dst_val, const char *prefix,
                                   PirType ty, PirOperand op,
                                   uint32_t src_line, uint32_t loc_idx) {
    if (dst_val == PIR_INVALID_ID) {
        dst_val = pir_fn_new_val(mod, fn, prefix, ty, bid, PIR_INVALID_ID, 0u);
    } else {
        fn->values.data[dst_val].def_block   = bid;
        fn->values.data[dst_val].param_index = 0u;
    }

    PirInst ci = pir_make_inst(PIR_OP_CONST, ty, src_line, loc_idx);
    pir_init_materialize_inst(mod, &ci, ty, op);
    ci.results[0] = dst_val;
    pir_fn_append_inst(fn, out_insts, ci);
    return dst_val;
}

void pir_dbg_value_set_undef(PirInst *ins, PirType ty) {
    if (!ins || ins->operand_count < 1u) return;
    memset(&ins->operands[0], 0, sizeof(ins->operands[0]));
    ins->operands[0].kind = PIR_OPER_UNDEF;
    ins->operands[0].type = ty;
}

PirValueId pir_val_alias_resolve(PirValueId *alias, uint32_t nvals, PirValueId v) {
    PirValueId root = v;
    uint32_t steps = 0u;
    while (root < nvals && alias[root] != PIR_INVALID_ID && steps < nvals) {
        root = alias[root];
        steps++;
    }
    PirValueId cur = v;
    while (cur != root && cur < nvals && alias[cur] != PIR_INVALID_ID) {
        PirValueId next = alias[cur];
        alias[cur] = root;
        cur = next;
    }
    return root;
}

void pir_ops_resolve_alias(PirValueId *alias, uint32_t nvals, PirOperand *ops, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL) {
            ops[i].u.val = pir_val_alias_resolve(alias, nvals, ops[i].u.val);
        }
    }
}

void pir_fn_apply_val_alias(PirFunction *fn, PirValueId *alias, uint32_t nvals) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            pir_ops_resolve_alias(alias, nvals, ins->operands, ins->operand_count);
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(ins, ti);
                pir_ops_resolve_alias(alias, nvals, bt->args, bt->arg_count);
            }
        }
    }
}

void pir_inst_clear_spec_flags(PirInst *ins) {
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) &&
        (ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) != 0u) {
        ins->flags &= ~(uint32_t)(PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U);
    }
    if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) &&
        (ins->flags & PIR_FLAG_UNSAFE) != 0u) {
        ins->flags &= ~(uint32_t)PIR_FLAG_UNSAFE;
    }
    if (ins->op == PIR_OP_PTR_ADD) {
        ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;
    }
    ins->flags &= ~(uint32_t)PIR_FLAG_FAST;
}

bool pir_operand_is_proven_bool_i8(const PirFunction *fn, PirOperand op) {
    uint64_t cv = 0u;
    if (pir_op_const_int(fn, op, &cv)) {
        return (cv & 0xffu) <= 1u;
    }
    for (uint32_t depth = 0u; depth < 16u && op.kind == PIR_OPER_VAL && fn && op.u.val < fn->values.len; ++depth) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
            (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE)) {
            return d->ty.kind == PIR_TYPE_SCALAR;
        }
        if ((d->op >= PIR_OP_ADD_OVF_S && d->op <= PIR_OP_MUL_OVF_U) ||
            d->op == PIR_OP_ADD_CARRY || d->op == PIR_OP_SUB_BORROW) {
            return d->results[1] == op.u.val;
        }
        return false;
    }
    return false;
}

bool pir_operand_eq_exact(PirOperand a, PirOperand b) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case PIR_OPER_VAL:
            return a.u.val == b.u.val;
        case PIR_OPER_IMM_INT:
            return pir_type_eq(a.type, b.type) &&
                   a.u.imm_int.lo == b.u.imm_int.lo &&
                   a.u.imm_int.hi == b.u.imm_int.hi &&
                   a.u.imm_int.is_negative == b.u.imm_int.is_negative;
        case PIR_OPER_IMM_FLOAT:
            return pir_type_eq(a.type, b.type) &&
                   pir_imm_float_bits(&a) == pir_imm_float_bits(&b);
        case PIR_OPER_SYM:
            return a.u.sym.is_func == b.u.sym.is_func &&
                   a.u.sym.offset == b.u.sym.offset &&
                   a.u.sym.name && b.u.sym.name &&
                   strcmp(a.u.sym.name, b.u.sym.name) == 0;
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            return true;
        case PIR_OPER_UNDEF:
            return pir_type_eq(a.type, b.type);
    }
    return false;
}

uint32_t pir_scalar_int_bits(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR) return 0u;
    if (ty.u.scalar == PIR_SCALAR_I8)   return 8u;
    if (ty.u.scalar == PIR_SCALAR_I16)  return 16u;
    if (ty.u.scalar == PIR_SCALAR_I32)  return 32u;
    if (ty.u.scalar == PIR_SCALAR_I64)  return 64u;
    return 0u;
}

uint64_t pir_mask_bits(uint32_t bits) {
    return (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
}

int64_t pir_sext_bits(uint64_t v, uint32_t bits) {
    if (bits >= 64u) return (int64_t)v;
    uint64_t m = pir_mask_bits(bits);
    v &= m;
    uint64_t sign = UINT64_C(1) << (bits - 1u);
    return (v & sign) ? (int64_t)(v | ~m) : (int64_t)v;
}

bool pir_cmp_invert(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_EQ)   { *out = PIR_OP_CMP_NE;   return true; }
    if (op == PIR_OP_CMP_NE)   { *out = PIR_OP_CMP_EQ;   return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LE_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LT_U; return true; }
    return false;
}

bool pir_cmp_swap(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_EQ)   { *out = PIR_OP_CMP_EQ;   return true; }
    if (op == PIR_OP_CMP_NE)   { *out = PIR_OP_CMP_NE;   return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LT_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LE_U; return true; }
    return false;
}

bool pir_eval_int_cmp_u64(PirOpcode op, uint64_t a, uint64_t b, uint32_t bits, uint64_t *out) {
    uint64_t m = pir_mask_bits(bits);
    uint64_t ua = a & m, ub = b & m;
    int64_t  sa = pir_sext_bits(ua, bits), sb = pir_sext_bits(ub, bits);
    if (op == PIR_OP_CMP_EQ)   { *out = (ua == ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_NE)   { *out = (ua != ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = (sa <  sb) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = (sa <= sb) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = (sa >  sb) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = (sa >= sb) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = (ua <  ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = (ua <= ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = (ua >  ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = (ua >= ub) ? 1u : 0u; return true; }
    return false;
}

bool pir_cmp_const_range_bound(PirOpcode op, uint64_t cv, uint32_t bits,
                               uint64_t *bound_out, bool *is_lo_out, bool *is_signed_out) {
    if (bits == 0u || bits > 64u) return false;
    uint64_t mask = pir_mask_bits(bits);
    cv &= mask;
    int64_t smin = pir_smin_bits(bits);
    int64_t smax = pir_smax_bits(bits);
    int64_t scv  = pir_sext_bits(cv, bits);

    if (op == PIR_OP_CMP_GE_S) {
        *bound_out = cv; *is_lo_out = true; *is_signed_out = true;
    } else if (op == PIR_OP_CMP_GT_S) {
        if (scv >= smax) return false;
        *bound_out = (cv + 1u) & mask; *is_lo_out = true; *is_signed_out = true;
    } else if (op == PIR_OP_CMP_LE_S) {
        *bound_out = cv; *is_lo_out = false; *is_signed_out = true;
    } else if (op == PIR_OP_CMP_LT_S) {
        if (scv <= smin) return false;
        *bound_out = (cv - 1u) & mask; *is_lo_out = false; *is_signed_out = true;
    } else if (op == PIR_OP_CMP_GE_U) {
        *bound_out = cv; *is_lo_out = true; *is_signed_out = false;
    } else if (op == PIR_OP_CMP_GT_U) {
        if (cv >= mask) return false;
        *bound_out = (cv + 1u) & mask; *is_lo_out = true; *is_signed_out = false;
    } else if (op == PIR_OP_CMP_LE_U) {
        *bound_out = cv; *is_lo_out = false; *is_signed_out = false;
    } else if (op == PIR_OP_CMP_LT_U) {
        if (cv == 0u) return false;
        *bound_out = (cv - 1u) & mask; *is_lo_out = false; *is_signed_out = false;
    } else {
        return false;
    }
    return true;
}

bool pir_ops_contain_val(const PirOperand *ops, uint32_t n, PirValueId v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val == v) return true;
    }
    return false;
}

bool pir_inst_uses_val(const PirInst *ins, PirValueId v) {
    if (pir_ops_contain_val(ins->operands, ins->operand_count, v)) return true;
    uint32_t nt = pir_inst_target_count(ins);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
        if (pir_ops_contain_val(bt->args, bt->arg_count, v)) return true;
    }
    return false;
}

static void bump_use_ops(uint32_t *uc, uint32_t nvals, const PirOperand *ops, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val < nvals) uc[ops[i].u.val]++;
    }
}

uint32_t *pir_fn_build_use_counts(const PirFunction *fn) {
    uint32_t nvals = fn->values.len;
    uint32_t *uc = (uint32_t *)calloc(nvals > 0u ? nvals : 1u, sizeof(uint32_t));
    if (!uc) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            bump_use_ops(uc, nvals, ins->operands, ins->operand_count);
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                bump_use_ops(uc, nvals, bt->args, bt->arg_count);
            }
        }
    }
    return uc;
}

void pir_fn_sanitize_dbg_refs(PirFunction *fn) {
    if (!fn || fn->blocks.len == 0u || fn->values.len == 0u) return;
    bool has_dbg_val_ref = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_dbg_val_ref; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) &&
                ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL) {
                has_dbg_val_ref = true;
                break;
            }
        }
    }
    if (!has_dbg_val_ref) return;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    uint32_t nvals = fn->values.len;
    bool       *val_def = (bool *)calloc(nvals, sizeof(bool));
    PirBlockId *def_blk = (PirBlockId *)malloc(nvals * sizeof(PirBlockId));
    uint32_t   *def_pos = (uint32_t *)calloc(nvals, sizeof(uint32_t));
    if (!val_def || !def_blk || !def_pos) abort();
    for (uint32_t v = 0u; v < nvals; ++v) def_blk[v] = PIR_INVALID_ID;

    for (uint32_t k = 0u; k < fn->param_count; ++k) {
        PirValueId pv = fn->params[k].val_id;
        if (pv < nvals) {
            val_def[pv] = true;
            def_blk[pv] = PIR_INVALID_ID;
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId pv = blk->params.data[k];
            if (pv < nvals) {
                val_def[pv] = true;
                def_blk[pv] = b;
                def_pos[pv] = 0u;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < nvals) {
                    val_def[rv] = true;
                    def_blk[rv] = b;
                    def_pos[rv] = j + 1u;
                }
            }
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op != PIR_OP_DBG_DECLARE && ins->op != PIR_OP_DBG_VALUE) ||
                ins->operand_count < 1u || ins->operands[0].kind != PIR_OPER_VAL) {
                continue;
            }
            PirValueId v = ins->operands[0].u.val;
            bool ok = (v < nvals && val_def[v]);
            if (ok && def_blk[v] != PIR_INVALID_ID) {
                if (def_blk[v] == b)      ok = (def_pos[v] <= j);
                else if (cfg.reachable[b]) ok = cfg.reachable[def_blk[v]] &&
                                                pir_dom_dominates(&dom, def_blk[v], b);
            }
            if (!ok) {
                PirType ty = (v < nvals) ? fn->values.data[v].type : ins->operands[0].type;
                pir_dbg_value_set_undef(ins, ty);
            }
        }
    }

    free(def_pos);
    free(def_blk);
    free(val_def);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
}

static PirInstId *build_alloca_roots_ex(const PirFunction *fn, bool allow_phi_ptrs,
                                        bool *has_any_out, uint8_t **depth_out) {
    uint32_t nvals = fn->values.len;
    PirInstId *root = (PirInstId *)malloc((nvals > 0u ? nvals : 1u) * sizeof(PirInstId));
    uint8_t *depth = depth_out
                     ? (uint8_t *)calloc(nvals > 0u ? nvals : 1u, sizeof(uint8_t))
                     : NULL;
    if (!root || (depth_out && !depth)) abort();
    for (uint32_t v = 0u; v < nvals; ++v) root[v] = PIR_INVALID_ID;
    bool has_any = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals) {
                root[ins->results[0]] = iid;
                has_any = true;
            }
        }
    }
    if (has_any) {
        const PirInstId MIXED = PIR_INVALID_ID - 1u;
        bool changed = true;
        for (uint32_t round = 0u; changed && round < 32u; ++round) {
            changed = false;
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY ||
                         pir_inst_is_ptr_bitcast(ins)) &&
                        ins->results[0] < nvals &&
                        ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals) {
                        PirValueId src = ins->operands[0].u.val;
                        PirValueId dst = ins->results[0];
                        if (root[src] != PIR_INVALID_ID && root[dst] != root[src]) {
                            root[dst] = root[src];
                            if (depth) {
                                depth[dst] = (depth[src] < 255u) ? (uint8_t)(depth[src] + 1u) : 255u;
                            }
                            changed = true;
                        }
                    }
                    if (allow_phi_ptrs) {
                        uint32_t nt = pir_inst_target_count(ins);
                        for (uint32_t ti = 0u; ti < nt; ++ti) {
                            const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                            if (bt->target >= fn->blocks.len) continue;
                            const PirBlock *tb = &fn->blocks.data[bt->target];
                            uint32_t na = bt->arg_count < tb->params.len ? bt->arg_count : tb->params.len;
                            for (uint32_t ai = 0u; ai < na; ++ai) {
                                PirValueId bp = tb->params.data[ai];
                                if (bp >= nvals || root[bp] == MIXED) continue;
                                PirOperand op = bt->args[ai];
                                PirInstId ar = (op.kind == PIR_OPER_VAL && op.u.val < nvals)
                                               ? root[op.u.val] : MIXED;
                                if (ar == PIR_INVALID_ID) continue;
                                if (root[bp] == PIR_INVALID_ID) {
                                    root[bp] = ar;
                                    changed = true;
                                } else if (root[bp] != ar) {
                                    root[bp] = MIXED;
                                    changed = true;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (allow_phi_ptrs) {
            bool mchg = false;
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    uint32_t nt = pir_inst_target_count(ins);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                        if (bt->target >= fn->blocks.len) continue;
                        const PirBlock *tb = &fn->blocks.data[bt->target];
                        uint32_t na = bt->arg_count < tb->params.len ? bt->arg_count : tb->params.len;
                        for (uint32_t ai = 0u; ai < na; ++ai) {
                            PirValueId bp = tb->params.data[ai];
                            if (bp >= nvals || root[bp] == PIR_INVALID_ID || root[bp] == MIXED) continue;
                            PirOperand op = bt->args[ai];
                            PirInstId ar = (op.kind == PIR_OPER_VAL && op.u.val < nvals)
                                           ? root[op.u.val] : PIR_INVALID_ID;
                            if (ar != root[bp]) {
                                root[bp] = MIXED;
                                mchg = true;
                            }
                        }
                    }
                }
            }
            while (mchg) {
                mchg = false;
                for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                    const PirBlock *blk = &fn->blocks.data[b];
                    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                        if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY ||
                             pir_inst_is_ptr_bitcast(ins)) &&
                            ins->results[0] < nvals && root[ins->results[0]] != MIXED &&
                            ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                            ins->operands[0].u.val < nvals && root[ins->operands[0].u.val] == MIXED) {
                            root[ins->results[0]] = MIXED;
                            mchg = true;
                        }
                    }
                }
            }
            for (uint32_t v = 0u; v < nvals; ++v) {
                if (root[v] == MIXED) root[v] = PIR_INVALID_ID;
            }
        }
    }
    if (has_any_out) *has_any_out = has_any;
    if (depth_out) *depth_out = depth;
    return root;
}

static PirInstId *pir_build_alloca_roots(const PirFunction *fn, bool *has_any_out) {
    return build_alloca_roots_ex(fn, false, has_any_out, NULL);
}

static bool *find_nonescaping_allocas_ex(const PirModule *mod, const PirFunction *fn,
                                         bool allow_store_dest, bool allow_phi_ptrs,
                                         PirAllocaUseFilter filter, void *user,
                                         PirInstId **root_alloca_out) {
    uint32_t ninsts = fn->insts.len;
    uint32_t nvals  = fn->values.len;
    bool *non_esc = (bool *)calloc(ninsts > 0u ? ninsts : 1u, sizeof(bool));
    if (!non_esc) abort();
    if (ninsts == 0u || nvals == 0u) {
        if (root_alloca_out) *root_alloca_out = pir_build_alloca_roots(fn, NULL);
        return non_esc;
    }

    bool has_any = false;
    uint8_t *depth = NULL;
    PirInstId *root_a = build_alloca_roots_ex(fn, allow_phi_ptrs, &has_any, &depth);
    if (!has_any) {
        free(depth);
        if (root_alloca_out) *root_alloca_out = root_a;
        else free(root_a);
        return non_esc;
    }

    uint32_t *use_count = pir_fn_build_use_counts(fn);
    for (uint32_t v = 0u; v < nvals; ++v) {
        if (root_a[v] != PIR_INVALID_ID) non_esc[root_a[v]] = true;
    }
    /* Stay aligned with pir_alias_decompose's 32-step derivation depth limit. */
    for (uint32_t v = 0u; v < nvals; ++v) {
        if (root_a[v] != PIR_INVALID_ID && depth[v] >= 32u) {
            non_esc[root_a[v]] = false;
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                const PirBlock *tb = (bt->target < fn->blocks.len) ? &fn->blocks.data[bt->target] : NULL;
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    PirOperand op = bt->args[ai];
                    if (op.kind == PIR_OPER_VAL && op.u.val < nvals &&
                        root_a[op.u.val] != PIR_INVALID_ID) {
                        if (allow_phi_ptrs && tb && ai < tb->params.len &&
                            tb->params.data[ai] < nvals &&
                            root_a[tb->params.data[ai]] == root_a[op.u.val]) {
                            continue;
                        }
                        non_esc[root_a[op.u.val]] = false;
                    }
                }
            }
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE ||
                ins->op == PIR_OP_LOAD) {
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                int64_t cv = 0;
                if ((pir_op_const_i64(fn, ins->operands[0], &cv) && cv == 0) ||
                    (pir_op_const_i64(fn, ins->operands[1], &cv) && cv == 0)) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY ||
                pir_inst_is_ptr_bitcast(ins)) {
                if (ins->operand_count >= 2u && ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals &&
                    root_a[ins->operands[1].u.val] != PIR_INVALID_ID) {
                    non_esc[root_a[ins->operands[1].u.val]] = false;
                }
                continue;
            }
            if (filter && filter(mod, fn, b, j, iid, ins, root_a, use_count, non_esc, user)) {
                continue;
            }
            if (allow_store_dest) {
                if (ins->op == PIR_OP_STORE) {
                    /* Storing the address itself escapes the alloca; storing TO it does not. */
                    if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        root_a[ins->operands[0].u.val] != PIR_INVALID_ID) {
                        non_esc[root_a[ins->operands[0].u.val]] = false;
                    }
                    continue;
                }
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk != PIR_STDLIB_MEM_NONE) {
                    if (mk != PIR_STDLIB_MEM_MEMCMP &&
                        ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                        use_count[ins->results[0]] > 0u &&
                        ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals &&
                        root_a[ins->operands[1].u.val] != PIR_INVALID_ID) {
                        non_esc[root_a[ins->operands[1].u.val]] = false;
                    }
                    continue;
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                if (op.kind == PIR_OPER_VAL && op.u.val < nvals &&
                    root_a[op.u.val] != PIR_INVALID_ID) {
                    non_esc[root_a[op.u.val]] = false;
                }
            }
        }
    }

    free(use_count);
    free(depth);
    if (root_alloca_out) *root_alloca_out = root_a;
    else free(root_a);
    return non_esc;
}

bool *pir_fn_find_nonescaping_allocas(const PirModule *mod, const PirFunction *fn,
                                      bool allow_store_dest,
                                      PirAllocaUseFilter filter, void *user,
                                      PirInstId **root_alloca_out) {
    return find_nonescaping_allocas_ex(mod, fn, allow_store_dest, false,
                                       filter, user, root_alloca_out);
}

const PirBranchTarget *pir_edge_get_unique_target(const PirFunction *fn,
                                                  PirBlockId from, PirBlockId to) {
    if (!fn || from >= fn->blocks.len) return NULL;
    const PirBlock *fb = &fn->blocks.data[from];
    if (fb->insts.len == 0u) return NULL;
    const PirInst *t = &fn->insts.data[fb->insts.data[fb->insts.len - 1u]];
    uint32_t nt = pir_inst_target_count(t);
    const PirBranchTarget *found = NULL;
    for (uint32_t i = 0u; i < nt; ++i) {
        const PirBranchTarget *bt = pir_inst_target_const(t, i);
        if (bt->target == to) {
            if (found) return NULL;
            found = bt;
        }
    }
    return found;
}

PirInstId pir_block_insert_inst_at(PirFunction *fn, PirBlockId bid,
                                   uint32_t pos, PirInst new_ins) {
    uint32_t rc = pir_inst_result_count(&new_ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(&new_ins, r);
        if (rv != PIR_INVALID_ID && rv < fn->values.len) {
            fn->values.data[rv].def_block = bid;
        }
    }
    PirInstId new_iid = pir_fn_append_inst(fn, NULL, new_ins);
    PirInstIdVec *insts = &fn->blocks.data[bid].insts;
    if (pos > insts->len) pos = insts->len;
    PIR_VEC_PUSH(insts, new_iid);
    for (uint32_t k = insts->len - 1u; k > pos; --k) {
        insts->data[k] = insts->data[k - 1u];
    }
    insts->data[pos] = new_iid;
    return new_iid;
}

uint32_t pir_block_non_dbg_count(const PirFunction *fn, const PirBlock *blk) {
    uint32_t n = 0u;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        if (!pir_inst_is_dbg(&fn->insts.data[blk->insts.data[j]])) n++;
    }
    return n;
}

uint32_t pir_block_prev_non_dbg(const PirFunction *fn, const PirBlock *blk, uint32_t before) {
    if (before > blk->insts.len) before = blk->insts.len;
    while (before > 0u) {
        before--;
        if (!pir_inst_is_dbg(&fn->insts.data[blk->insts.data[before]])) return before;
    }
    return UINT32_MAX;
}

uint64_t pir_global_byte_size(const PirGlobal *g, uint8_t ptr_bytes) {
    if (!g) return 0u;
    if (g->flat_size > 0u) return g->flat_size;
    if (g->has_type) {
        uint32_t bits = pir_type_bits(g->type, ptr_bytes);
        if (bits > 0u) return (uint64_t)(bits / 8u);
    }
    uint64_t total = 0u;
    for (uint32_t i = 0u; i < g->item_count; ++i) {
        const PirGlobalItem *it = &g->items[i];
        uint64_t sz = 0u;
        switch (it->kind) {
            case PIR_GITEM_BYTES:
            case PIR_GITEM_ZERO:
                sz = it->len;
                break;
            case PIR_GITEM_INT:
            case PIR_GITEM_FLOAT:
                sz = (uint64_t)(pir_scalar_bits(it->item_scalar, ptr_bytes) / 8u);
                break;
            case PIR_GITEM_RELOC:
                sz = (uint64_t)ptr_bytes;
                break;
            case PIR_GITEM_REL32:
                sz = 4u;
                break;
        }
        if (sz > UINT64_MAX - total) return 0u;
        total += sz;
    }
    return total;
}

PirValueId pir_emit_un(PirModule *mod, PirFunction *fn, PirBlockId bid,
                       PirOpcode op, PirType inst_ty, PirType res_ty,
                       PirOperand a, const char *name, uint32_t sline, uint32_t loc_idx) {
    PirValueId v = pir_fn_new_val(mod, fn, name, res_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, inst_ty, sline, loc_idx);
    ins.operands      = pir_alloc_ops(mod, 1u);
    ins.operands[0]   = a;
    ins.operand_count = 1u;
    ins.results[0]    = v;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    return v;
}

PirValueId pir_emit_bin(PirModule *mod, PirFunction *fn, PirBlockId bid,
                        PirOpcode op, PirType inst_ty, PirType res_ty, uint32_t flags,
                        PirOperand a, PirOperand b, const char *name,
                        uint32_t sline, uint32_t loc_idx) {
    PirValueId v = pir_fn_new_val(mod, fn, name, res_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, inst_ty, sline, loc_idx);
    ins.flags         = flags;
    ins.operands      = pir_alloc_ops(mod, 2u);
    ins.operands[0]   = a;
    ins.operands[1]   = b;
    ins.operand_count = 2u;
    ins.results[0]    = v;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    return v;
}

PirValueId pir_emit_select(PirModule *mod, PirFunction *fn, PirBlockId bid,
                           PirType ty, PirOperand cond, PirOperand tval, PirOperand fval,
                           const char *name, uint32_t sline, uint32_t loc_idx) {
    PirValueId v = pir_fn_new_val(mod, fn, name, ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(PIR_OP_SELECT, ty, sline, loc_idx);
    ins.operands      = pir_alloc_ops(mod, 3u);
    ins.operands[0]   = cond;
    ins.operands[1]   = tval;
    ins.operands[2]   = fval;
    ins.operand_count = 3u;
    ins.results[0]    = v;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    return v;
}

static PirOperand remap_op_opt(PirOperand op, const PirValueId *val_map, uint32_t val_map_len) {
    if (val_map && op.kind == PIR_OPER_VAL && op.u.val < val_map_len &&
        val_map[op.u.val] != PIR_INVALID_ID) {
        op.u.val = val_map[op.u.val];
    }
    return op;
}

PirInst pir_clone_inst_remapped(PirModule *mod, PirFunction *dst_fn,
                                PirBlockId dst_bid, const PirInst *orig,
                                PirValueId *val_map, uint32_t val_map_len,
                                const PirBlockId *blk_map, uint32_t blk_map_len,
                                const char *alloc_prefix) {
    PirInst ni = *orig;
    if (orig->operand_count > 0u && orig->operands) {
        ni.operands = pir_alloc_ops(mod, orig->operand_count);
        for (uint32_t oi = 0u; oi < orig->operand_count; ++oi) {
            ni.operands[oi] = remap_op_opt(orig->operands[oi], val_map, val_map_len);
        }
    } else {
        ni.operands = NULL;
    }

    if (orig->shuffle_len > 0u && orig->shuffle_mask) {
        ni.shuffle_mask = (uint8_t *)pir_arena_alloc(&mod->arena, orig->shuffle_len);
        memcpy(ni.shuffle_mask, orig->shuffle_mask, orig->shuffle_len);
    }

    uint32_t rc = pir_inst_result_count(orig);
    if (alloc_prefix || val_map) {
        pir_inst_alloc_results(mod, &ni, rc);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId old_rv = pir_inst_result(orig, r);
            if (old_rv != PIR_INVALID_ID && old_rv < val_map_len) {
                PirValueId nrv;
                if (alloc_prefix) {
                    PirType rty = dst_fn->values.data[old_rv].type;
                    nrv = pir_fn_new_val(mod, dst_fn, alloc_prefix, rty, dst_bid, PIR_INVALID_ID, r);
                    val_map[old_rv] = nrv;
                } else {
                    nrv = val_map[old_rv];
                }
                pir_inst_set_result(&ni, r, nrv);
            }
        }
    } else if (orig->result_count > 2u && orig->extra_results) {
        uint32_t ex = orig->result_count - 2u;
        ni.extra_results = (PirValueId *)pir_arena_alloc(&mod->arena, (size_t)ex * sizeof(PirValueId));
        memcpy(ni.extra_results, orig->extra_results, (size_t)ex * sizeof(PirValueId));
    }

    memset(ni.targets, 0, sizeof(ni.targets));
    ni.targets[0].target = PIR_INVALID_ID;
    ni.targets[1].target = PIR_INVALID_ID;
    ni.switch_cases      = NULL;
    ni.switch_case_count = 0u;

    uint32_t nt = pir_inst_target_count(orig);
    if (nt > 0u) {
        if (orig->op == PIR_OP_SWITCH && orig->switch_case_count > 0u && orig->switch_cases) {
            ni.switch_case_count = orig->switch_case_count;
            ni.switch_cases = (PirSwitchCase *)pir_arena_alloc(
                &mod->arena, (size_t)orig->switch_case_count * sizeof(PirSwitchCase));
            memcpy(ni.switch_cases, orig->switch_cases,
                   (size_t)orig->switch_case_count * sizeof(PirSwitchCase));
        }
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *obt = pir_inst_target_const(orig, ti);
            PirBranchTarget *nbt = pir_inst_target(&ni, ti);
            nbt->target = (blk_map && obt->target < blk_map_len &&
                           blk_map[obt->target] != PIR_INVALID_ID)
                          ? blk_map[obt->target] : obt->target;
            nbt->arg_count = obt->arg_count;
            if (obt->arg_count > 0u && obt->args) {
                nbt->args = pir_alloc_ops(mod, obt->arg_count);
                for (uint32_t ai = 0u; ai < obt->arg_count; ++ai) {
                    nbt->args[ai] = remap_op_opt(obt->args[ai], val_map, val_map_len);
                }
            } else {
                nbt->args = NULL;
            }
        }
    }

    return ni;
}

static bool verify_after_pass(const PirModule *mod, const PirTargetSpec *target,
                              PirDiag *diag, bool changed) {
#ifdef PIR_VERIFY_ALL
    if (!changed) return true;
    return pir_verify_module(mod, PIR_VERIFY_LIR, target, diag);
#else
    (void)mod; (void)target; (void)diag; (void)changed;
    return true;
#endif
}

typedef bool (*FnPassSimple)(PirModule *, PirFunction *);
typedef bool (*FnPassTarget)(PirModule *, PirFunction *, const PirTargetSpec *);

typedef struct {
    uint64_t epoch;
    uint64_t cfg_epoch;
    bool     cfg_aggr;
    uint64_t dce_epoch;
    uint64_t m2r_epoch;
    bool     m2r_o3;
    uint64_t gvn_epoch;
    bool     gvn_aggr;
    bool     gvn_o3;
    bool     gvn_divrem;
    bool     gvn_rptr64;
    uint64_t licm_epoch;
    bool     licm_load_sr;
    uint64_t dse_epoch;
    uint64_t lvec_epoch;
    bool     lvec_o3;
    uint64_t unsw_epoch;
    uint64_t lrot_epoch;
    uint64_t unroll_epoch;
    uint32_t unroll_trips;
    uint32_t unroll_insts;
    bool     unroll_mb;
    uint64_t slp_epoch;
} OptFnState;

typedef struct {
    PirModule           *mod;
    const PirTargetSpec *target;
    PirDiag             *diag;
    OptFnState          *fn_st;
    uint32_t             fn_cap;
} OptPipe;

static void pipe_ensure_fn_state(OptPipe *p) {
    uint32_t nf = p->mod->funcs.len;
    if (nf <= p->fn_cap) return;
    OptFnState *ns = (OptFnState *)realloc(p->fn_st, (size_t)nf * sizeof(OptFnState));
    if (!ns) abort();
    memset(ns + p->fn_cap, 0, (size_t)(nf - p->fn_cap) * sizeof(OptFnState));
    for (uint32_t i = p->fn_cap; i < nf; ++i) {
        ns[i].epoch = 1u;
    }
    p->fn_st  = ns;
    p->fn_cap = nf;
}

static void pipe_bump_all(OptPipe *p) {
    pipe_ensure_fn_state(p);
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        p->fn_st[fi].epoch++;
    }
}

static inline bool pipe_fn_eligible(const PirModule *mod, uint32_t fi) {
    return mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm == NULL;
}

static bool run_simple(OptPipe *p, FnPassSimple pass, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (pipe_fn_eligible(p->mod, fi)) {
            if (pass(p->mod, &p->mod->funcs.data[fi])) {
                p->fn_st[fi].epoch++;
                ch = true;
            }
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_target(OptPipe *p, FnPassTarget pass, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (pipe_fn_eligible(p->mod, fi)) {
            if (pass(p->mod, &p->mod->funcs.data[fi], p->target)) {
                p->fn_st[fi].epoch++;
                ch = true;
            }
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool is_whole_program_entry_name(const char *name) {
    if (!name) return false;
    bool is_raw = pir_sym_is_raw(name);
    const char *base = is_raw ? (name + 1) : name;
    if (strcmp(base, "main") == 0 ||
        strcmp(base, "_start") == 0 ||
        strcmp(base, "wmain") == 0 ||
        strcmp(base, "WinMain") == 0 ||
        strcmp(base, "wWinMain") == 0 ||
        strcmp(base, "efi_main") == 0) {
        return true;
    }
    return is_raw && strcmp(base, "_main") == 0;
}

static bool is_whole_program_runtime_hook(const char *name) {
    if (!name) return false;
    const char *base = pir_sym_is_raw(name) ? (name + 1) : name;
    return strncmp(base, "__pir_", 6u) == 0 ||
           strncmp(base, "_pir_", 5u) == 0 ||
           strcmp(base, "_init") == 0 ||
           strcmp(base, "_fini") == 0;
}

static bool module_has_raw_asm(const PirModule *mod) {
    if (mod->module_asms.len > 0u) return true;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->naked_asm != NULL) return true;
    }
    return false;
}

static bool sym_mentioned_in_raw_asm(const PirModule *mod, const char *name) {
    if (!name) return false;
    const char *asm_name = pir_sym_is_raw(name) ? (name + 1) : name;
    if (asm_name[0] == '\0') return false;
    for (uint32_t ai = 0u; ai < mod->module_asms.len; ++ai) {
        if (mod->module_asms.data[ai] &&
            strstr(mod->module_asms.data[ai], asm_name) != NULL) {
            return true;
        }
    }
    for (uint32_t nfi = 0u; nfi < mod->funcs.len; ++nfi) {
        const PirFunction *nf = &mod->funcs.data[nfi];
        if (nf->is_defined && nf->naked_asm != NULL &&
            strstr(nf->naked_asm, asm_name) != NULL) {
            return true;
        }
    }
    return false;
}

static void mark_sym_chain_preserved(const PirModule *mod, const PirSymMap *fn_map,
                                     const PirSymMap *gl_map, const PirSymMap *al_map,
                                     const char *name, bool *keep_fn, bool *keep_gl) {
    const char *cur = name;
    for (uint32_t step = 0u; cur != NULL && step <= mod->aliases.len; ++step) {
        uint32_t id = PIR_INVALID_ID;
        if (pir_symmap_get(fn_map, cur, &id)) {
            keep_fn[id] = true;
            return;
        }
        if (pir_symmap_get(gl_map, cur, &id)) {
            keep_gl[id] = true;
            return;
        }
        if (al_map && pir_symmap_get(al_map, cur, &id) && id < mod->aliases.len) {
            cur = mod->aliases.data[id].target;
            continue;
        }
        break;
    }
}

/* Whole-program executable internalization: when a real defined entry point exists
 * (main, _start, wmain, WinMain, wWinMain, efi_main), convert non-root strong exported
 * and hidden definitions (functions and globals) to PIR_LINK_INTERNAL so IPA-CP,
 * single-caller inlining, readonly-global promotion, and dead-symbol pruning can
 * optimize across all merged translation units. */
void pir_opt_internalize_whole_program(PirModule *mod) {
    if (!mod) return;
    uint32_t nfuncs   = mod->funcs.len;
    uint32_t nglobals = mod->globals.len;
    if (nfuncs == 0u && nglobals == 0u) return;

    /* Strict safety gate: require a real defined non-internal executable entry point. */
    bool has_entry = false;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined &&
            fn->linkage != PIR_LINK_INTERNAL &&
            fn->linkage != PIR_LINK_EXTERN &&
            is_whole_program_entry_name(fn->name)) {
            has_entry = true;
            break;
        }
    }
    if (!has_entry) {
        for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
            const PirAlias *al = &mod->aliases.data[ai];
            if (al->linkage != PIR_LINK_INTERNAL &&
                al->linkage != PIR_LINK_EXTERN &&
                is_whole_program_entry_name(al->name)) {
                has_entry = true;
                break;
            }
        }
    }
    if (!has_entry) return;

    PirSymMap fn_map = {0};
    PirSymMap gl_map = {0};
    PirSymMap al_map = {0};
    pir_symmap_init(&fn_map, nfuncs + 1u);
    pir_symmap_init(&gl_map, nglobals + 1u);
    if (mod->aliases.len > 0u) {
        pir_symmap_init(&al_map, mod->aliases.len + 1u);
    }

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->name) {
            pir_symmap_put_if_absent(&fn_map, fn->name, fi);
        }
    }
    for (uint32_t gi = 0u; gi < nglobals; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage != PIR_LINK_EXTERN && g->name) {
            pir_symmap_put_if_absent(&gl_map, g->name, gi);
        }
    }
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (al->name) {
            pir_symmap_put_if_absent(&al_map, al->name, ai);
        }
    }

    bool *keep_fn = (bool *)calloc((size_t)(nfuncs > 0u ? nfuncs : 1u), sizeof(bool));
    bool *keep_gl = (bool *)calloc((size_t)(nglobals > 0u ? nglobals : 1u), sizeof(bool));
    if (!keep_fn || !keep_gl) abort();

    const PirSymMap *al_map_ptr = (mod->aliases.len > 0u) ? &al_map : NULL;

    /* Preserve all targets of non-internal aliases (export/hidden/weak). */
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (al->linkage != PIR_LINK_INTERNAL) {
            mark_sym_chain_preserved(mod, &fn_map, &gl_map, al_map_ptr,
                                     al->target, keep_fn, keep_gl);
        }
    }

    /* Preserve custom-section globals (e.g. .init_array, __DATA,__mod_init_func,
     * constructors/destructors/used tables) and all symbols they reference. */
    for (uint32_t gi = 0u; gi < nglobals; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        if (g->section != NULL && g->section[0] != '\0') {
            keep_gl[gi] = true;
            for (uint32_t k = 0u; k < g->item_count; ++k) {
                const PirGlobalItem *it = &g->items[k];
                if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
                    mark_sym_chain_preserved(mod, &fn_map, &gl_map, al_map_ptr,
                                             it->sym_name, keep_fn, keep_gl);
                    if (it->kind == PIR_GITEM_REL32) {
                        mark_sym_chain_preserved(mod, &fn_map, &gl_map, al_map_ptr,
                                                 it->rel_base, keep_fn, keep_gl);
                    }
                }
            }
        }
    }

    bool has_raw_asm = module_has_raw_asm(mod);

    /* Internalize eligible strong defined functions. */
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->is_weak_extern) continue;
        if (fn->linkage != PIR_LINK_EXPORT && fn->linkage != PIR_LINK_HIDDEN) continue;
        if (keep_fn[fi]) continue;
        if (fn->naked_asm != NULL || (fn->attrs & PIR_FATTR_NAKED) != 0u) continue;
        if (fn->section != NULL && fn->section[0] != '\0') continue;
        if (!fn->name || is_whole_program_entry_name(fn->name) ||
            is_whole_program_runtime_hook(fn->name)) {
            continue;
        }
        if (has_raw_asm && sym_mentioned_in_raw_asm(mod, fn->name)) continue;
        fn->linkage = PIR_LINK_INTERNAL;
    }

    /* Internalize eligible strong defined globals. */
    for (uint32_t gi = 0u; gi < nglobals; ++gi) {
        PirGlobal *g = &mod->globals.data[gi];
        if (g->is_weak_extern) continue;
        if (g->linkage != PIR_LINK_EXPORT && g->linkage != PIR_LINK_HIDDEN) continue;
        if (keep_gl[gi]) continue;
        if (g->section != NULL && g->section[0] != '\0') continue;
        if (!g->name || is_whole_program_runtime_hook(g->name)) continue;
        if (has_raw_asm && sym_mentioned_in_raw_asm(mod, g->name)) continue;
        g->linkage = PIR_LINK_INTERNAL;
    }

    free(keep_gl);
    free(keep_fn);
    if (mod->aliases.len > 0u) pir_symmap_destroy(&al_map);
    pir_symmap_destroy(&gl_map);
    pir_symmap_destroy(&fn_map);
}

static void mark_sym_alive_by_name(const PirModule *mod, const PirSymMap *fn_map,
                                   const PirSymMap *gl_map, const PirSymMap *al_map,
                                   const char *name,
                                   bool *fn_alive, uint32_t *fn_wl, uint32_t *fn_wl_len,
                                   bool *gl_alive, uint32_t *gl_wl, uint32_t *gl_wl_len) {
    const char *cur = name;
    for (uint32_t step = 0u; cur != NULL && step <= mod->aliases.len; ++step) {
        uint32_t id = PIR_INVALID_ID;
        if (pir_symmap_get(fn_map, cur, &id)) {
            if (!fn_alive[id]) {
                fn_alive[id] = true;
                fn_wl[(*fn_wl_len)++] = id;
            }
            return;
        }
        if (pir_symmap_get(gl_map, cur, &id)) {
            if (!gl_alive[id]) {
                gl_alive[id] = true;
                gl_wl[(*gl_wl_len)++] = id;
            }
            return;
        }
        if (al_map && pir_symmap_get(al_map, cur, &id) && id < mod->aliases.len) {
            cur = mod->aliases.data[id].target;
            continue;
        }
        break;
    }
}

static void mark_sym_ops_alive(const PirModule *mod, const PirSymMap *fn_map,
                               const PirSymMap *gl_map, const PirSymMap *al_map,
                               const PirOperand *ops, uint32_t n,
                               bool *fn_alive, uint32_t *fn_wl, uint32_t *fn_wl_len,
                               bool *gl_alive, uint32_t *gl_wl, uint32_t *gl_wl_len) {
    uint32_t nfuncs   = mod->funcs.len;
    uint32_t nglobals = mod->globals.len;
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind != PIR_OPER_SYM || !ops[i].u.sym.name) continue;
        if (ops[i].u.sym.is_func) {
            uint32_t cid = ops[i].u.sym.id;
            if (cid < nfuncs && mod->funcs.data[cid].is_defined &&
                mod->funcs.data[cid].name &&
                strcmp(mod->funcs.data[cid].name, ops[i].u.sym.name) == 0) {
                if (!fn_alive[cid]) {
                    fn_alive[cid] = true;
                    fn_wl[(*fn_wl_len)++] = cid;
                }
                continue;
            }
        } else {
            uint32_t gid = ops[i].u.sym.id;
            if (gid < nglobals && mod->globals.data[gid].linkage != PIR_LINK_EXTERN &&
                mod->globals.data[gid].name &&
                strcmp(mod->globals.data[gid].name, ops[i].u.sym.name) == 0) {
                if (!gl_alive[gid]) {
                    gl_alive[gid] = true;
                    gl_wl[(*gl_wl_len)++] = gid;
                }
                continue;
            }
        }
        mark_sym_alive_by_name(mod, fn_map, gl_map, al_map, ops[i].u.sym.name,
                               fn_alive, fn_wl, fn_wl_len,
                               gl_alive, gl_wl, gl_wl_len);
    }
}

/* Prune defined PIR_LINK_INTERNAL functions and globals that are unreachable from all
 * external roots (non-internal symbols, entry points, naked/custom-section definitions,
 * aliases, and module/naked assembly). */
void pir_opt_prune_dead_internal_funcs(PirModule *mod) {
    if (!mod) return;
    uint32_t nfuncs   = mod->funcs.len;
    uint32_t nglobals = mod->globals.len;
    if (nfuncs == 0u && nglobals == 0u) return;

    bool has_internal_def = false;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->linkage == PIR_LINK_INTERNAL) {
            has_internal_def = true;
            break;
        }
    }
    if (!has_internal_def) {
        for (uint32_t gi = 0u; gi < nglobals; ++gi) {
            if (mod->globals.data[gi].linkage == PIR_LINK_INTERNAL) {
                has_internal_def = true;
                break;
            }
        }
    }
    if (!has_internal_def) return;

    PirSymMap fn_map = {0};
    PirSymMap gl_map = {0};
    PirSymMap al_map = {0};
    pir_symmap_init(&fn_map, nfuncs + 1u);
    pir_symmap_init(&gl_map, nglobals + 1u);
    if (mod->aliases.len > 0u) {
        pir_symmap_init(&al_map, mod->aliases.len + 1u);
    }

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->name) {
            pir_symmap_put_if_absent(&fn_map, fn->name, fi);
        }
    }
    for (uint32_t gi = 0u; gi < nglobals; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage != PIR_LINK_EXTERN && g->name) {
            pir_symmap_put_if_absent(&gl_map, g->name, gi);
        }
    }
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (al->name) {
            pir_symmap_put_if_absent(&al_map, al->name, ai);
        }
    }

    size_t fn_cap = (size_t)(nfuncs > 0u ? nfuncs : 1u);
    size_t gl_cap = (size_t)(nglobals > 0u ? nglobals : 1u);
    bool     *fn_alive = (bool *)calloc(fn_cap, sizeof(bool));
    uint32_t *fn_wl    = (uint32_t *)malloc(fn_cap * sizeof(uint32_t));
    bool     *gl_alive = (bool *)calloc(gl_cap, sizeof(bool));
    uint32_t *gl_wl    = (uint32_t *)malloc(gl_cap * sizeof(uint32_t));
    if (!fn_alive || !fn_wl || !gl_alive || !gl_wl) abort();
    uint32_t fn_wl_len = 0u;
    uint32_t gl_wl_len = 0u;

    bool has_raw_asm = module_has_raw_asm(mod);
    const PirSymMap *al_map_ptr = (mod->aliases.len > 0u) ? &al_map : NULL;

    /* 1a. Root live functions: non-internal, naked, custom-section, entry point, or raw asm. */
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        bool is_root = (fn->linkage != PIR_LINK_INTERNAL) ||
                       (fn->naked_asm != NULL) ||
                       ((fn->attrs & PIR_FATTR_NAKED) != 0u) ||
                       (fn->section != NULL) ||
                       is_whole_program_entry_name(fn->name) ||
                       (has_raw_asm && sym_mentioned_in_raw_asm(mod, fn->name));
        if (is_root && !fn_alive[fi]) {
            fn_alive[fi] = true;
            fn_wl[fn_wl_len++] = fi;
        }
    }

    /* 1b. Root live globals: non-internal, custom-section, or raw asm. */
    for (uint32_t gi = 0u; gi < nglobals; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        bool is_root = (g->linkage != PIR_LINK_INTERNAL) ||
                       (g->section != NULL) ||
                       (has_raw_asm && sym_mentioned_in_raw_asm(mod, g->name));
        if (is_root && !gl_alive[gi]) {
            gl_alive[gi] = true;
            gl_wl[gl_wl_len++] = gi;
        }
    }

    /* 2. All alias targets must remain defined per verifier invariants. */
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        mark_sym_alive_by_name(mod, &fn_map, &gl_map, al_map_ptr,
                               mod->aliases.data[ai].target,
                               fn_alive, fn_wl, &fn_wl_len,
                               gl_alive, gl_wl, &gl_wl_len);
    }

    /* 3. Joint transitive reachability across live functions and live global initializers. */
    uint32_t fn_head = 0u;
    uint32_t gl_head = 0u;
    while (fn_head < fn_wl_len || gl_head < gl_wl_len) {
        while (fn_head < fn_wl_len) {
            const PirFunction *fn = &mod->funcs.data[fn_wl[fn_head++]];
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    mark_sym_ops_alive(mod, &fn_map, &gl_map, al_map_ptr,
                                       ins->operands, ins->operand_count,
                                       fn_alive, fn_wl, &fn_wl_len,
                                       gl_alive, gl_wl, &gl_wl_len);
                    uint32_t nt = pir_inst_target_count(ins);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                        mark_sym_ops_alive(mod, &fn_map, &gl_map, al_map_ptr,
                                           bt->args, bt->arg_count,
                                           fn_alive, fn_wl, &fn_wl_len,
                                           gl_alive, gl_wl, &gl_wl_len);
                    }
                }
            }
        }
        while (gl_head < gl_wl_len) {
            const PirGlobal *g = &mod->globals.data[gl_wl[gl_head++]];
            for (uint32_t k = 0u; k < g->item_count; ++k) {
                const PirGlobalItem *it = &g->items[k];
                if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
                    mark_sym_alive_by_name(mod, &fn_map, &gl_map, al_map_ptr,
                                           it->sym_name,
                                           fn_alive, fn_wl, &fn_wl_len,
                                           gl_alive, gl_wl, &gl_wl_len);
                    if (it->kind == PIR_GITEM_REL32) {
                        mark_sym_alive_by_name(mod, &fn_map, &gl_map, al_map_ptr,
                                               it->rel_base,
                                               fn_alive, fn_wl, &fn_wl_len,
                                               gl_alive, gl_wl, &gl_wl_len);
                    }
                }
            }
        }
    }

    /* 4. Turn dead defined internal functions and globals into unreferenced extern declarations
     * so verifier, optimizer, and assembly/object emission all skip them cleanly without
     * shifting function or global IDs. */
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->linkage == PIR_LINK_INTERNAL && !fn_alive[fi]) {
            fn->is_defined     = false;
            fn->linkage        = PIR_LINK_EXTERN;
            fn->is_weak_extern = false;
            fn->dbg_id         = PIR_INVALID_ID;
        }
    }
    for (uint32_t gi = 0u; gi < nglobals; ++gi) {
        PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_INTERNAL && !gl_alive[gi]) {
            g->linkage        = PIR_LINK_EXTERN;
            g->is_weak_extern = false;
            g->items          = NULL;
            g->item_count     = 0u;
            g->is_zeroinit    = false;
            g->is_braced      = false;
            g->section        = NULL;
            g->flat_size      = 0u;
            g->dbg_id         = PIR_INVALID_ID;
        }
    }

    free(gl_wl);
    free(gl_alive);
    free(fn_wl);
    free(fn_alive);
    if (mod->aliases.len > 0u) pir_symmap_destroy(&al_map);
    pir_symmap_destroy(&gl_map);
    pir_symmap_destroy(&fn_map);
}

/* Promote initialized (and bounded zero-initialized) internal .data/.bss globals
 * that are never written and never escape (only reached by non-volatile loads and
 * null/equality comparisons through addr/copy/ptr_add/select chains) to
 * PIR_GSEG_RODATA so GVN can fold constant loads and alias analysis can treat them
 * as immutable. */
static bool pir_opt_promote_readonly_internal_globals(PirModule *mod,
                                                      const PirTargetSpec *target) {
    uint32_t ng = mod->globals.len;
    if (ng == 0u || mod->module_asms.len > 0u) return false;

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm != NULL) {
            return false;
        }
    }

    uint8_t ptr_b = target ? target->ptr_bytes : 8u;
    bool *cand = (bool *)calloc(ng, sizeof(bool));
    if (!cand) abort();
    uint32_t ncand = 0u;
    for (uint32_t gi = 0u; gi < ng; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_INTERNAL && g->seg == PIR_GSEG_DATA &&
            !g->is_weak_extern && g->addrspace == 0u && g->section == NULL) {
            if (g->is_zeroinit) {
                uint64_t gsz = pir_global_byte_size(g, ptr_b);
                if (gsz > 0u && gsz <= 262144u) {
                    cand[gi] = true;
                    ncand++;
                }
            } else if (g->item_count > 0u) {
                bool has_reloc = false;
                for (uint32_t k = 0u; k < g->item_count; ++k) {
                    if (g->items[k].kind == PIR_GITEM_RELOC ||
                        g->items[k].kind == PIR_GITEM_REL32) {
                        has_reloc = true;
                        break;
                    }
                }
                if (!has_reloc) {
                    cand[gi] = true;
                    ncand++;
                }
            }
        }
    }
    if (ncand == 0u) {
        free(cand);
        return false;
    }

    /* Any global targeted by an alias or referenced in a global initializer escapes. */
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (!al->target) continue;
        uint32_t gi = pir_mod_find_global_by_name(mod, al->target, PIR_INVALID_ID, NULL);
        if (gi < ng && cand[gi]) { cand[gi] = false; ncand--; }
    }
    for (uint32_t gi = 0u; gi < ng; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            const PirGlobalItem *it = &g->items[k];
            if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
                if (it->sym_name) {
                    uint32_t tg = pir_mod_find_global_by_name(mod, it->sym_name, PIR_INVALID_ID, NULL);
                    if (tg < ng && cand[tg]) { cand[tg] = false; ncand--; }
                }
                if (it->kind == PIR_GITEM_REL32 && it->rel_base) {
                    uint32_t tg = pir_mod_find_global_by_name(mod, it->rel_base, PIR_INVALID_ID, NULL);
                    if (tg < ng && cand[tg]) { cand[tg] = false; ncand--; }
                }
            }
        }
    }
    if (ncand == 0u) {
        free(cand);
        return false;
    }

    /* Scan every defined function: track values derived from each candidate global's address. */
    for (uint32_t fi = 0u; fi < mod->funcs.len && ncand > 0u; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        uint32_t nvals = fn->values.len;
        /* Track per-value set of referenced candidate globals via a fixed-point pass:
         * val_gid[v] == PIR_INVALID_ID (none), < ng (single global), or UINT32_MAX-1 (multi -> check).
         * To handle select(c, @g1, @g2) cleanly without losing precision, run per-value bitset
         * only for the small set of globals actually referenced in fn. */
        uint32_t ref_gids[64];
        uint32_t nref = 0u;

        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_SYM || ins->operands[k].u.sym.is_func) continue;
                    uint32_t gi = pir_mod_find_global(mod, &ins->operands[k]);
                    if (gi >= ng || !cand[gi]) continue;
                    bool safe_direct = (ins->op == PIR_OP_ADDR && k == 0u) ||
                                       (ins->op == PIR_OP_LOAD && k == 0u &&
                                        (ins->flags & PIR_FLAG_VOLATILE) == 0u) ||
                                       (ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE);
                    if (!safe_direct) {
                        cand[gi] = false;
                        ncand--;
                        continue;
                    }
                    if (ins->op == PIR_OP_ADDR) {
                        bool seen = false;
                        for (uint32_t r = 0u; r < nref; ++r) {
                            if (ref_gids[r] == gi) { seen = true; break; }
                        }
                        if (!seen) {
                            if (nref < 64u) ref_gids[nref++] = gi;
                            else { cand[gi] = false; ncand--; }
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_SYM && !bt->args[k].u.sym.is_func) {
                            uint32_t gi = pir_mod_find_global(mod, &bt->args[k]);
                            if (gi < ng && cand[gi]) { cand[gi] = false; ncand--; }
                        }
                    }
                }
            }
        }
        if (nref == 0u || nvals == 0u) continue;

        uint64_t *val_mask = (uint64_t *)calloc(nvals, sizeof(uint64_t));
        if (!val_mask) abort();
        uint64_t escaped_mask = 0u;

        /* Seed masks from PIR_OP_ADDR instructions. */
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_ADDR && ins->operand_count == 1u &&
                    ins->results[0] < nvals &&
                    ins->operands[0].kind == PIR_OPER_SYM && !ins->operands[0].u.sym.is_func) {
                    uint32_t gi = pir_mod_find_global(mod, &ins->operands[0]);
                    for (uint32_t r = 0u; r < nref; ++r) {
                        if (ref_gids[r] == gi) {
                            val_mask[ins->results[0]] |= (UINT64_C(1) << r);
                            break;
                        }
                    }
                }
            }
        }

        /* Propagate derived pointer masks through copy / ptr_add / select until fixed point. */
        bool changed = true;
        while (changed) {
            changed = false;
            for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (ins->results[0] >= nvals) continue;
                    uint64_t add_m = 0u;
                    if (ins->op == PIR_OP_COPY && ins->operand_count == 1u &&
                        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                        add_m = val_mask[ins->operands[0].u.val];
                    } else if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                               ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                        add_m = val_mask[ins->operands[0].u.val];
                    } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
                        if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                            add_m |= val_mask[ins->operands[1].u.val];
                        }
                        if (ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val < nvals) {
                            add_m |= val_mask[ins->operands[2].u.val];
                        }
                    }
                    if ((add_m & ~val_mask[ins->results[0]]) != 0u) {
                        val_mask[ins->results[0]] |= add_m;
                        changed = true;
                    }
                }
            }
        }

        /* Verify every use of a derived pointer is read-only / non-escaping. */
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
                    uint64_t m = val_mask[ins->operands[k].u.val];
                    if (m == 0u) continue;
                    bool safe_use =
                        (ins->op == PIR_OP_LOAD && k == 0u && (ins->flags & PIR_FLAG_VOLATILE) == 0u) ||
                        (ins->op == PIR_OP_COPY && k == 0u) ||
                        (ins->op == PIR_OP_PTR_ADD && k == 0u) ||
                        (ins->op == PIR_OP_SELECT && (k == 1u || k == 2u)) ||
                        (ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE);
                    if (!safe_use) {
                        escaped_mask |= m;
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nvals) {
                            escaped_mask |= val_mask[bt->args[k].u.val];
                        }
                    }
                }
            }
        }

        for (uint32_t r = 0u; r < nref; ++r) {
            if ((escaped_mask & (UINT64_C(1) << r)) != 0u) {
                uint32_t gi = ref_gids[r];
                if (cand[gi]) { cand[gi] = false; ncand--; }
            }
        }
        free(val_mask);
    }

    bool promoted = false;
    for (uint32_t gi = 0u; gi < ng; ++gi) {
        if (cand[gi]) {
            mod->globals.data[gi].seg = PIR_GSEG_RODATA;
            promoted = true;
        }
    }
    free(cand);
    return promoted;
}

static bool pir_opt_divrem_to_mulsub(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target) return false;
    bool changed = false;
    uint32_t max_b = target->caps.max_int_bits > 0u ? (uint32_t)target->caps.max_int_bits : 64u;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirInstIdVec out = {0};
        uint32_t n = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < n; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst copy  = fn->insts.data[iid];
            uint32_t cbits = pir_scalar_int_bits(copy.ty);
            if ((copy.op == PIR_OP_REM_U || copy.op == PIR_OP_REM_S) &&
                copy.operand_count == 2u && copy.results[0] != PIR_INVALID_ID &&
                copy.operands[0].kind != PIR_OPER_UNDEF &&
                copy.operands[1].kind != PIR_OPER_UNDEF &&
                cbits > 0u && cbits <= max_b) {
                PirOpcode want_div = (copy.op == PIR_OP_REM_U) ? PIR_OP_DIV_U : PIR_OP_DIV_S;
                PirValueId qval = PIR_INVALID_ID;
                for (uint32_t k = 0u; k < out.len; ++k) {
                    const PirInst *prev = &fn->insts.data[out.data[k]];
                    if (prev->op != want_div || !pir_type_eq(prev->ty, copy.ty) ||
                        prev->operand_count != 2u || prev->results[0] == PIR_INVALID_ID) {
                        continue;
                    }
                    if (!pir_operand_eq_exact(prev->operands[0], copy.operands[0]) ||
                        !pir_operand_eq_exact(prev->operands[1], copy.operands[1])) {
                        continue;
                    }
                    /* Trap-compatibility: if rem can trap, div must already have trapped identically. */
                    if ((copy.flags & PIR_FLAG_UNSAFE) == 0u &&
                        (prev->flags & PIR_FLAG_UNSAFE) != 0u) {
                        continue;
                    }
                    if (copy.op == PIR_OP_REM_S &&
                        (copy.flags & PIR_FLAG_UNSAFE) == 0u &&
                        (copy.flags & PIR_FLAG_WRAP) == 0u &&
                        (prev->flags & PIR_FLAG_WRAP) != 0u) {
                        continue;
                    }
                    qval = prev->results[0];
                    break;
                }
                if (qval != PIR_INVALID_ID) {
                    uint32_t ln = copy.src_line, lc = copy.loc_idx;
                    PirInst mul = pir_make_inst(PIR_OP_MUL, copy.ty, ln, lc);
                    mul.flags         = PIR_FLAG_NONE;
                    mul.operand_count = 2u;
                    mul.operands      = pir_alloc_ops(mod, 2u);
                    mul.operands[0]   = pir_op_val(qval, copy.ty);
                    mul.operands[1]   = copy.operands[1];
                    mul.results[0]    = pir_fn_new_val(mod, fn, "dm_p", copy.ty, b, PIR_INVALID_ID, 0u);
                    pir_fn_append_inst(fn, &out, mul);

                    PirInst sub = pir_make_inst(PIR_OP_SUB, copy.ty, ln, lc);
                    sub.flags         = PIR_FLAG_NONE;
                    sub.operand_count = 2u;
                    sub.operands      = pir_alloc_ops(mod, 2u);
                    sub.operands[0]   = copy.operands[0];
                    sub.operands[1]   = pir_op_val(mul.results[0], copy.ty);
                    sub.results[0]    = copy.results[0];
                    pir_fn_append_inst(fn, &out, sub);
                    changed = true;
                    continue;
                }
            }
            PIR_VEC_PUSH(&out, iid);
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = out;
    }
    return changed;
}

static bool block_is_small_jmp_trampoline(const PirFunction *fn, PirBlockId tb,
                                          PirBlockId *dst_out) {
    if (tb >= fn->blocks.len) return false;
    const PirBlock *tblk = &fn->blocks.data[tb];
    if (tblk->insts.len == 0u) return false;
    const PirInst *tterm = &fn->insts.data[tblk->insts.data[tblk->insts.len - 1u]];
    if (tterm->op != PIR_OP_JMP) return false;
    uint32_t non_dbg = 0u;
    for (uint32_t j = 0u; j < tblk->insts.len; ++j) {
        if (!pir_inst_is_dbg(&fn->insts.data[tblk->insts.data[j]])) {
            if (++non_dbg > 2u) return false;
        }
    }
    PirBlockId dst = pir_inst_target_const(tterm, 0u)->target;
    if (dst >= fn->blocks.len) return false;
    if (dst_out) *dst_out = dst;
    return true;
}

static bool block_reaches_via_trampoline(const PirFunction *fn, PirBlockId from_b,
                                         PirBlockId to_b) {
    if (from_b >= fn->blocks.len) return false;
    const PirBlock *blk = &fn->blocks.data[from_b];
    if (blk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
    uint32_t nt = pir_inst_target_count(term);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        PirBlockId dst = pir_inst_target_const(term, ti)->target;
        if (dst == to_b) return true;
        PirBlockId hop = PIR_INVALID_ID;
        if (block_is_small_jmp_trampoline(fn, dst, &hop) && hop == to_b) {
            return true;
        }
    }
    return false;
}

/* Identify the loop header whose block parameters feed block `b`:
 * handles 1-block self-loops (`b -> b`), 2-block loops (`h -> b -> h`), and
 * 1-hop unconditional-jmp trampoline blocks inserted by partial unrolling or edge splitting. */
static PirBlockId find_loop_param_block(const PirFunction *fn, PirBlockId b) {
    if (block_reaches_via_trampoline(fn, b, b)) {
        return b;
    }
    const PirBlock *blk = &fn->blocks.data[b];
    if (blk->params.len == 0u && blk->insts.len > 0u) {
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId dst = pir_inst_target_const(term, ti)->target;
            if (dst < fn->blocks.len && dst != b &&
                block_reaches_via_trampoline(fn, dst, b)) {
                return dst;
            }
            PirBlockId hop = PIR_INVALID_ID;
            if (block_is_small_jmp_trampoline(fn, dst, &hop) &&
                hop != b && block_reaches_via_trampoline(fn, hop, b)) {
                return hop;
            }
        }
    }
    return PIR_INVALID_ID;
}

/* Mark serial scalar FP reduction chains (length >= 2) accumulating onto a loop block's
 * 1..2 scalar FP block parameters so pir_opt_fma_contract leaves them as lower-latency
 * fmul + fadd instead of 4-cycle serial fmadd chains. */
static void fma_mark_serial_scalar_accum_chains(const PirFunction *fn, PirBlockId b,
                                                bool *skip_fma, uint32_t orig_ninsts) {
    const PirBlock *blk = &fn->blocks.data[b];
    if (blk->insts.len < 2u) return;

    PirBlockId param_blk = find_loop_param_block(fn, b);
    if (param_blk == PIR_INVALID_ID) return;

    const PirBlock *pblk = &fn->blocks.data[param_blk];
    PirValueId fp_params[2];
    uint32_t fp_param_cnt = 0u;
    for (uint32_t k = 0u; k < pblk->params.len; ++k) {
        PirValueId pv = pblk->params.data[k];
        if (pv >= fn->values.len) continue;
        PirType pt = fn->values.data[pv].type;
        if (pt.kind == PIR_TYPE_SCALAR &&
            (pt.u.scalar == PIR_SCALAR_F32 || pt.u.scalar == PIR_SCALAR_F64)) {
            if (fp_param_cnt < 2u) fp_params[fp_param_cnt] = pv;
            fp_param_cnt++;
        }
    }
    if (fp_param_cnt == 0u || fp_param_cnt > 2u) return;

    PirInstId *chain = (PirInstId *)malloc(blk->insts.len * sizeof(PirInstId));
    uint8_t   *dep_fp = (uint8_t *)calloc(fn->values.len > 0u ? fn->values.len : 1u, sizeof(uint8_t));
    if (!chain || !dep_fp) abort();
    for (uint32_t pi = 0u; pi < fp_param_cnt; ++pi) {
        dep_fp[fp_params[pi]] = 1u;
    }
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        PirInstId iid = blk->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->results[0] == PIR_INVALID_ID || ins->results[0] >= fn->values.len) continue;
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            if (ins->operands[k].kind == PIR_OPER_VAL &&
                ins->operands[k].u.val < fn->values.len &&
                dep_fp[ins->operands[k].u.val]) {
                dep_fp[ins->results[0]] = 1u;
                break;
            }
        }
    }
    for (uint32_t pi = 0u; pi < fp_param_cnt; ++pi) {
        PirValueId cur = fp_params[pi];
        uint32_t clen = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (iid >= orig_ninsts) continue;
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op != PIR_OP_FADD && ins->op != PIR_OP_FSUB) ||
                ins->ty.kind != PIR_TYPE_SCALAR ||
                ins->operand_count != 2u ||
                ins->results[0] == PIR_INVALID_ID) {
                continue;
            }
            uint32_t cur_side = 2u;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == cur) {
                cur_side = 0u;
            } else if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == cur) {
                cur_side = 1u;
            }
            if (cur_side < 2u) {
                /* If the non-accumulator operand also depends on a loop-carried FP param
                 * (e.g. Clenshaw recurrence `B0 = 2*X*B1 - B2 + CS(NI)`), the fmul is
                 * already on the recurrence critical path and contracting to FMA reduces
                 * latency rather than increasing it. Only skip FMA for independent products. */
                PirOperand other = ins->operands[1u - cur_side];
                bool other_dep = (other.kind == PIR_OPER_VAL &&
                                  other.u.val < fn->values.len &&
                                  dep_fp[other.u.val] != 0u);
                if (!other_dep) {
                    chain[clen++] = iid;
                }
                cur = ins->results[0];
            }
        }
        if (clen >= 1u) {
            for (uint32_t k = 0u; k < clen; ++k) {
                skip_fma[chain[k]] = true;
            }
        }
    }
    free(dep_fp);
    free(chain);
}

static bool pir_op_is_assoc_int(PirOpcode op) {
    return op == PIR_OP_ADD || op == PIR_OP_MUL ||
           op == PIR_OP_XOR || op == PIR_OP_AND || op == PIR_OP_OR;
}

static bool pir_reassoc_int_flags_ok(PirOpcode op, uint32_t flags) {
    if (flags == PIR_FLAG_NONE) return true;
    if (op == PIR_OP_ADD || op == PIR_OP_MUL) {
        return (flags & ~(uint32_t)(PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) == 0u;
    }
    return false;
}

/* Reassociate exact, trap/unsafe-free associative integer reduction chains
 * (add/mul/xor/and/or with flags == PIR_FLAG_NONE) into register-pressure-bounded
 * balanced trees using an eager carry-stack emitter. Handles both loop-carried
 * accumulators (keeping acc at the root for 1-op recurrence latency) and
 * straight-line unrolled reduction chains. */
static bool pir_opt_reassoc_int_chains(PirModule *mod, PirFunction *fn,
                                       const PirTargetSpec *target,
                                       const uint32_t *shared_uses, uint32_t shared_nvals) {
    if (fn->values.len == 0u || fn->insts.len == 0u) return false;
    /* Do not inflate live-register pressure on tiny-register MCUs (<=8 alloc GPRs). */
    if (target && target->caps.alloc_gpr > 0u && target->caps.alloc_gpr <= 8u) return false;
    uint32_t max_level = (target && target->caps.alloc_gpr > 0u &&
                          target->caps.alloc_gpr < 16u) ? 2u : 3u;

    bool changed = false;
    uint32_t orig_nvals  = shared_uses ? shared_nvals : fn->values.len;
    uint32_t orig_ninsts = fn->insts.len;
    uint32_t *owned_uses = shared_uses ? NULL : pir_fn_build_use_counts(fn);
    const uint32_t *uses = shared_uses ? shared_uses : owned_uses;
    uint8_t  *done_inst = (uint8_t *)calloc(orig_ninsts, sizeof(uint8_t));
    if (!done_inst) abort();

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (fn->blocks.data[b].insts.len < 4u) continue;

        /* Detect loop-parameter block (if any) so loop-carried accumulators stay at the root. */
        PirBlockId param_blk = find_loop_param_block(fn, b);

        /* Collect original instruction list snapshot for block b so insertions never
         * disturb the root-discovery walk. */
        uint32_t snap_len = fn->blocks.data[b].insts.len;
        PirInstId *snap = (PirInstId *)malloc((size_t)snap_len * sizeof(PirInstId));
        if (!snap) abort();
        memcpy(snap, fn->blocks.data[b].insts.data, (size_t)snap_len * sizeof(PirInstId));

        for (uint32_t sj = snap_len; sj-- > 0u; ) {
            PirInstId root_iid = snap[sj];
            if (root_iid >= orig_ninsts || done_inst[root_iid]) continue;
            const PirInst *root = &fn->insts.data[root_iid];
            if (!pir_op_is_assoc_int(root->op) ||
                !pir_reassoc_int_flags_ok(root->op, root->flags) ||
                root->ty.kind != PIR_TYPE_SCALAR || root->operand_count != 2u ||
                root->results[0] == PIR_INVALID_ID || root->results[0] >= orig_nvals) {
                continue;
            }
            uint32_t ibits = pir_scalar_int_bits(root->ty);
            if (ibits < 8u) continue;
            if (target && target->caps.max_int_bits > 0u && ibits > target->caps.max_int_bits) {
                continue;
            }

            PirOpcode  op  = root->op;
            PirType    ity = root->ty;
            PirInstId  rev_iid[32];
            PirOperand rev_term[32];
            uint32_t   clen = 0u;
            PirInstId  cur_iid = root_iid;
            PirOperand base_op;
            memset(&base_op, 0, sizeof(base_op));

            while (clen < 32u) {
                const PirInst *ci = &fn->insts.data[cur_iid];
                rev_iid[clen] = cur_iid;
                PirInstId prev_iid = PIR_INVALID_ID;
                PirOperand other_op;
                memset(&other_op, 0, sizeof(other_op));

                for (uint32_t side = 0u; side < 2u; ++side) {
                    PirOperand cand = ci->operands[side];
                    if (cand.kind != PIR_OPER_VAL || cand.u.val >= orig_nvals) continue;
                    PirValueId cv = cand.u.val;
                    if (uses[cv] != 1u) continue;
                    if (fn->values.data[cv].def_block != b) continue;
                    PirInstId did = fn->values.data[cv].def_inst;
                    if (did == PIR_INVALID_ID || did >= orig_ninsts || done_inst[did]) continue;
                    const PirInst *di = &fn->insts.data[did];
                    if (di->op != op || !pir_reassoc_int_flags_ok(op, di->flags) ||
                        !pir_type_eq(di->ty, ity) || di->operand_count != 2u ||
                        di->results[0] != cv || di->results[1] != PIR_INVALID_ID) {
                        continue;
                    }
                    prev_iid = did;
                    other_op = ci->operands[1u - side];
                    break;
                }

                if (prev_iid != PIR_INVALID_ID && clen + 1u < 32u) {
                    rev_term[clen] = other_op;
                    clen++;
                    cur_iid = prev_iid;
                } else {
                    /* Bottom of chain: pick loop param (if any) as base_op, else operand 0. */
                    bool op1_is_param = false;
                    if (param_blk != PIR_INVALID_ID && ci->operands[1].kind == PIR_OPER_VAL) {
                        const PirBlock *pblk = &fn->blocks.data[param_blk];
                        for (uint32_t k = 0u; k < pblk->params.len; ++k) {
                            if (pblk->params.data[k] == ci->operands[1].u.val) {
                                op1_is_param = true;
                                break;
                            }
                        }
                    }
                    if (op1_is_param) {
                        base_op        = ci->operands[1];
                        rev_term[clen] = ci->operands[0];
                    } else {
                        base_op        = ci->operands[0];
                        rev_term[clen] = ci->operands[1];
                    }
                    clen++;
                    break;
                }
            }

            /* Mark all visited chain links so inner links are not re-started. */
            for (uint32_t k = 0u; k < clen; ++k) done_inst[rev_iid[k]] = 1u;

            bool is_loop_acc = false;
            if (param_blk != PIR_INVALID_ID && base_op.kind == PIR_OPER_VAL) {
                const PirBlock *pblk = &fn->blocks.data[param_blk];
                for (uint32_t k = 0u; k < pblk->params.len; ++k) {
                    if (pblk->params.data[k] == base_op.u.val) {
                        is_loop_acc = true;
                        break;
                    }
                }
            }
            if (is_loop_acc ? (clen < 4u) : (clen < 3u)) continue;
            /* Do not balance straight-line i8 boolean AND/OR chains (e.g. loop-vectorization
             * alias-check guards): balancing increases peak live register pressure with negligible
             * latency gain and can spill loop-invariant outer registers. */
            if (!is_loop_acc && (op == PIR_OP_AND || op == PIR_OP_OR) &&
                ity.kind == PIR_TYPE_SCALAR && ity.u.scalar == PIR_SCALAR_I8) {
                continue;
            }

            /* Reverse into forward block order: chain_iid[0..clen-1], terms[0..clen-1]. */
            PirInstId  chain_iid[32];
            PirOperand terms[32];
            for (uint32_t k = 0u; k < clen; ++k) {
                chain_iid[k] = rev_iid[clen - 1u - k];
                terms[k]     = rev_term[clen - 1u - k];
            }

            /* Build ordered leaf list + anchor instruction IDs (monotonically increasing in b). */
            PirOperand leaves[33];
            PirInstId  anchors[33];
            uint32_t   nleaves = 0u;
            bool       has_acc = false;
            PirOperand run_acc;
            memset(&run_acc, 0, sizeof(run_acc));
            if (is_loop_acc) {
                has_acc = true;
                run_acc = base_op;
                for (uint32_t k = 0u; k < clen; ++k) {
                    leaves[nleaves]  = terms[k];
                    anchors[nleaves] = chain_iid[k];
                    nleaves++;
                }
            } else {
                leaves[nleaves]  = base_op;
                anchors[nleaves] = chain_iid[0];
                nleaves++;
                for (uint32_t k = 0u; k < clen; ++k) {
                    leaves[nleaves]  = terms[k];
                    anchors[nleaves] = chain_iid[k];
                    nleaves++;
                }
            }

            /* Emit balanced tree eagerly via carry-stack at each leaf's anchor position. */
            uint32_t ln = fn->insts.data[chain_iid[clen - 1u]].src_line;
            uint32_t lc = fn->insts.data[chain_iid[clen - 1u]].loc_idx;
            PirOperand stk_val[8];
            uint32_t   stk_lvl[8];
            uint32_t   sp = 0u;
            uint32_t   cur_pos = 0u;
            for (uint32_t k = 0u; k < nleaves; ++k) {
                while (cur_pos < fn->blocks.data[b].insts.len &&
                       fn->blocks.data[b].insts.data[cur_pos] != anchors[k]) {
                    cur_pos++;
                }
                stk_val[sp] = leaves[k];
                stk_lvl[sp] = 0u;
                sp++;
                while (sp >= 2u && stk_lvl[sp - 1u] == stk_lvl[sp - 2u]) {
                    if (k + 1u == nleaves && sp == 2u && !has_acc) break;
                    PirOperand rhs = stk_val[sp - 1u];
                    PirOperand lhs = stk_val[sp - 2u];
                    uint32_t   lvl = stk_lvl[sp - 1u] + 1u;
                    sp -= 2u;

                    PirValueId sv = pir_fn_new_val(mod, fn, "rsum", ity, b, PIR_INVALID_ID, 0u);
                    PirInst si = pir_make_inst(op, ity, ln, lc);
                    si.flags         = PIR_FLAG_NONE;
                    si.operand_count = 2u;
                    si.operands      = pir_alloc_ops(mod, 2u);
                    si.operands[0]   = lhs;
                    si.operands[1]   = rhs;
                    si.results[0]    = sv;
                    pir_block_insert_inst_at(fn, b, cur_pos++, si);

                    if (lvl >= max_level && k + 1u < nleaves) {
                        if (!has_acc) {
                            run_acc = pir_op_val(sv, ity);
                            has_acc = true;
                        } else {
                            PirValueId av = pir_fn_new_val(mod, fn, "rsum", ity, b,
                                                           PIR_INVALID_ID, 0u);
                            PirInst ai = pir_make_inst(op, ity, ln, lc);
                            ai.flags         = PIR_FLAG_NONE;
                            ai.operand_count = 2u;
                            ai.operands      = pir_alloc_ops(mod, 2u);
                            ai.operands[0]   = run_acc;
                            ai.operands[1]   = pir_op_val(sv, ity);
                            ai.results[0]    = av;
                            pir_block_insert_inst_at(fn, b, cur_pos++, ai);
                            run_acc = pir_op_val(av, ity);
                        }
                    } else {
                        stk_val[sp] = pir_op_val(sv, ity);
                        stk_lvl[sp] = lvl;
                        sp++;
                    }
                }
            }

            while (cur_pos < fn->blocks.data[b].insts.len &&
                   fn->blocks.data[b].insts.data[cur_pos] != chain_iid[clen - 1u]) {
                cur_pos++;
            }
            uint32_t target_sp = has_acc ? 1u : 2u;
            while (sp > target_sp) {
                PirOperand rhs = stk_val[sp - 1u];
                PirOperand lhs = stk_val[sp - 2u];
                sp -= 2u;
                PirValueId sv = pir_fn_new_val(mod, fn, "rsum", ity, b, PIR_INVALID_ID, 0u);
                PirInst si = pir_make_inst(op, ity, ln, lc);
                si.flags         = PIR_FLAG_NONE;
                si.operand_count = 2u;
                si.operands      = pir_alloc_ops(mod, 2u);
                si.operands[0]   = lhs;
                si.operands[1]   = rhs;
                si.results[0]    = sv;
                pir_block_insert_inst_at(fn, b, cur_pos++, si);
                stk_val[sp] = pir_op_val(sv, ity);
                stk_lvl[sp] = 0u;
                sp++;
            }

            PirInst *last = &fn->insts.data[chain_iid[clen - 1u]];
            /* Clear [unsafe_s]/[unsafe_u] to wrapping PIR_FLAG_NONE on reassociated nodes
             * so intermediate wraparound never introduces UB on originally defined inputs. */
            last->flags = PIR_FLAG_NONE;
            if (has_acc) {
                last->operands[0] = run_acc;
                last->operands[1] = stk_val[0];
            } else {
                last->operands[0] = stk_val[0];
                last->operands[1] = stk_val[1];
            }
            changed = true;
        }
        free(snap);
    }

    free(done_inst);
    free(owned_uses);
    return changed;
}

/* Reassociate serial `[fast]` scalar FP `fadd` reduction chains of length >= 4 onto
 * a loop block's FP accumulator parameter into a balanced pairwise tree plus a single
 * `fadd [fast] %acc, %tree_sum`, and balance exact trap/unsafe-free integer associative
 * reduction chains (`add`/`mul`/`xor`/`and`/`or`). Breaks long serial dependency chains
 * and enables SLP/FMA and pipeline scheduling. */
static bool pir_opt_reassoc_fast_accum_chains(PirModule *mod, PirFunction *fn,
                                              const PirTargetSpec *target) {
    if (fn->values.len == 0u) return false;
    bool has_cand_blk = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (fn->blocks.data[b].insts.len >= 4u) {
            has_cand_blk = true;
            break;
        }
    }
    if (!has_cand_blk) return false;
    bool changed = false;
    uint32_t orig_nvals = fn->values.len;
    uint32_t *uses = pir_fn_build_use_counts(fn);

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len < 5u) continue;
        PirBlockId param_blk = find_loop_param_block(fn, b);
        if (param_blk == PIR_INVALID_ID) continue;

        const PirBlock *pblk = &fn->blocks.data[param_blk];
        PirValueId fp_params[2];
        uint32_t fp_param_cnt = 0u;
        for (uint32_t k = 0u; k < pblk->params.len; ++k) {
            PirValueId pv = pblk->params.data[k];
            if (pv >= orig_nvals) continue;
            PirType pt = fn->values.data[pv].type;
            if (pt.kind == PIR_TYPE_SCALAR &&
                (pt.u.scalar == PIR_SCALAR_F32 || pt.u.scalar == PIR_SCALAR_F64)) {
                if (fp_param_cnt < 2u) fp_params[fp_param_cnt] = pv;
                fp_param_cnt++;
            }
        }
        if (fp_param_cnt == 0u || fp_param_cnt > 2u) continue;

        for (uint32_t pi = 0u; pi < fp_param_cnt; ++pi) {
            PirValueId acc = fp_params[pi];
            PirValueId cur = acc;
            uint32_t   chain_idx[32];
            PirInstId  chain_iid[32];
            PirOperand terms[32];
            uint32_t   clen = 0u;
            bool       ok = true;
            uint32_t   ninsts_b = fn->blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < ninsts_b; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op != PIR_OP_FADD || (ins->flags & PIR_FLAG_FAST) == 0u ||
                    ins->ty.kind != PIR_TYPE_SCALAR || ins->operand_count != 2u ||
                    ins->results[0] == PIR_INVALID_ID || ins->results[0] >= orig_nvals) {
                    continue;
                }
                PirOperand t_op;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == cur) {
                    t_op = ins->operands[1];
                } else if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == cur) {
                    t_op = ins->operands[0];
                } else {
                    continue;
                }
                if (t_op.kind == PIR_OPER_VAL && (t_op.u.val == acc || t_op.u.val == cur)) {
                    ok = false; break;
                }
                if (clen >= 32u) { ok = false; break; }
                chain_idx[clen] = j;
                chain_iid[clen] = iid;
                terms[clen]     = t_op;
                clen++;
                cur = ins->results[0];
            }
            if (!ok || clen < 4u) continue;
            for (uint32_t k = 0u; k + 1u < clen; ++k) {
                PirValueId rv = fn->insts.data[chain_iid[k]].results[0];
                if (rv >= orig_nvals || uses[rv] != 1u) { ok = false; break; }
            }
            if (!ok) continue;

            PirOperand cur_terms[32];
            uint32_t nt = clen;
            for (uint32_t k = 0u; k < clen; ++k) cur_terms[k] = terms[k];
            uint32_t ins_pos = chain_idx[clen - 1u];
            PirType  fty = fn->values.data[acc].type;
            uint32_t ln  = fn->insts.data[chain_iid[clen - 1u]].src_line;
            uint32_t lc  = fn->insts.data[chain_iid[clen - 1u]].loc_idx;
            while (nt > 1u) {
                uint32_t next_nt = 0u;
                for (uint32_t k = 0u; k + 1u < nt; k += 2u) {
                    PirValueId sv = pir_fn_new_val(mod, fn, "rsum", fty, b, PIR_INVALID_ID, 0u);
                    PirInst si = pir_make_inst(PIR_OP_FADD, fty, ln, lc);
                    si.flags         = PIR_FLAG_FAST;
                    si.operand_count = 2u;
                    si.operands      = pir_alloc_ops(mod, 2u);
                    si.operands[0]   = cur_terms[k];
                    si.operands[1]   = cur_terms[k + 1u];
                    si.results[0]    = sv;
                    pir_block_insert_inst_at(fn, b, ins_pos++, si);
                    cur_terms[next_nt++] = pir_op_val(sv, fty);
                }
                if ((nt & 1u) != 0u) cur_terms[next_nt++] = cur_terms[nt - 1u];
                nt = next_nt;
            }
            PirInst *last = &fn->insts.data[chain_iid[clen - 1u]];
            last->operands[0] = pir_op_val(acc, fty);
            last->operands[1] = cur_terms[0];
            changed = true;
        }
    }
    if (pir_opt_reassoc_int_chains(mod, fn, target, changed ? NULL : uses, orig_nvals)) {
        changed = true;
    }
    free(uses);
    return changed;
}

/* Contract `fadd/fsub` with a single-use `fmul` into single-rounding `fma` when
 * BOTH carry `[fast]` or `[contract]` and the target provides native hardware FMA
 * (scalar via `has_hw_fma`, vector via `has_hw_vec_fma`). Preserves strict IEEE 754
 * semantics when neither flag is set, and keeps `[fast]` on the resulting `fma` only
 * when both inputs had `[fast]` (otherwise `[contract]`). */
static bool pir_opt_fma_contract(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target) return false;
    /* On Cortex-M4F FPv4-SP (Thumb-2), scalar vfma.f32 takes 3 cycles whereas
     * vmul.f32 + vadd.f32 takes 2 cycles; keep has_hw_fma for explicit fmaf(),
     * but skip scalar contraction here. */
    bool scalar_fma_ok = target->caps.has_hw_fma && target->arch != PIR_ARCH_THUMB2;
    if (!scalar_fma_ok && !target->caps.has_hw_vec_fma) return false;
    if (fn->values.len == 0u) return false;

    const uint32_t fma_allow = PIR_FLAG_FAST | PIR_FLAG_CONTRACT;
    bool has_contract_fp = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_contract_fp; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_FADD || ins->op == PIR_OP_FSUB) &&
                (ins->flags & fma_allow) != 0u) {
                has_contract_fp = true;
                break;
            }
        }
    }
    if (!has_contract_fp) return false;

    bool changed = false;

    uint32_t orig_nvals  = fn->values.len;
    uint32_t orig_ninsts = fn->insts.len;
    uint32_t *uses = pir_fn_build_use_counts(fn);
    bool *skip_fma = orig_ninsts ? (bool *)calloc(orig_ninsts, sizeof(bool)) : NULL;
    if (orig_ninsts && !skip_fma) abort();

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (scalar_fma_ok && skip_fma) {
            fma_mark_serial_scalar_accum_chains(fn, b, skip_fma, orig_ninsts);
        }
        for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst *ins = &fn->insts.data[iid];
            if ((ins->op != PIR_OP_FADD && ins->op != PIR_OP_FSUB) ||
                ins->operand_count != 2u || (ins->flags & fma_allow) == 0u) {
                continue;
            }
            if (ins->ty.kind == PIR_TYPE_SCALAR && skip_fma &&
                iid < orig_ninsts && skip_fma[iid]) {
                continue;
            }
            bool hw_ok = (ins->ty.kind == PIR_TYPE_SCALAR && scalar_fma_ok) ||
                         (ins->ty.kind == PIR_TYPE_VECTOR && target->caps.has_hw_vec_fma &&
                          pir_vec_bits(ins->ty.u.vec) <= target->caps.max_simd_bits);
            if (!hw_ok) continue;

            bool is_sub = (ins->op == PIR_OP_FSUB);
            for (uint32_t side = 0u; side < 2u; ++side) {
                PirOperand mop = ins->operands[side];
                if (mop.kind != PIR_OPER_VAL || mop.u.val >= orig_nvals ||
                    uses[mop.u.val] != 1u) {
                    continue;
                }
                PirInstId mid = fn->values.data[mop.u.val].def_inst;
                if (mid == PIR_INVALID_ID) continue;
                const PirInst *mul = &fn->insts.data[mid];
                if (mul->op != PIR_OP_FMUL || mul->operand_count != 2u ||
                    (mul->flags & fma_allow) == 0u ||
                    !pir_type_eq(mul->ty, ins->ty)) {
                    continue;
                }
                uint32_t fma_flags = (ins->flags & mul->flags & PIR_FLAG_FAST);
                if (fma_flags == 0u) {
                    fma_flags = PIR_FLAG_CONTRACT;
                } else if ((ins->flags & PIR_FLAG_CONTRACT) != 0u &&
                           (mul->flags & PIR_FLAG_CONTRACT) != 0u) {
                    fma_flags |= PIR_FLAG_CONTRACT;
                }
                PirOperand a  = mul->operands[0];
                PirOperand bv = mul->operands[1];
                PirOperand c  = ins->operands[1u - side];
                PirType fty   = ins->ty;
                uint32_t ln   = ins->src_line;
                uint32_t lc   = ins->loc_idx;
                if (is_sub) {
                    /* fsub(fmul(a,b), c) -> fma(a, b, fneg(c)); fsub(c, fmul(a,b)) -> fma(fneg(a), b, c) */
                    PirOperand neg_src = (side == 0u) ? c : a;
                    PirValueId nv = pir_fn_new_val(mod, fn, "fman", fty, b, PIR_INVALID_ID, 0u);
                    PirInst ni = pir_make_inst(PIR_OP_FNEG, fty, ln, lc);
                    ni.operand_count = 1u;
                    ni.operands      = pir_alloc_ops(mod, 1u);
                    ni.operands[0]   = neg_src;
                    ni.results[0]    = nv;
                    pir_block_insert_inst_at(fn, b, j, ni);
                    j++;
                    if (side == 0u) c = pir_op_val(nv, fty);
                    else            a = pir_op_val(nv, fty);
                    ins = &fn->insts.data[iid];
                }
                PirOperand *nops = pir_alloc_ops(mod, 3u);
                nops[0] = a;
                nops[1] = bv;
                nops[2] = c;
                ins->op            = PIR_OP_FMA;
                ins->flags         = fma_flags;
                ins->operands      = nops;
                ins->operand_count = 3u;
                uses[mop.u.val]    = 0u;
                changed = true;
                break;
            }
        }
    }
    free(skip_fma);
    free(uses);
    return changed;
}

static bool run_dce(OptPipe *p) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->dce_epoch == st->epoch) continue;
        if (pir_opt_dce_ex(p->mod, &p->mod->funcs.data[fi])) {
            st->epoch++;
            ch = true;
        } else {
            st->dce_epoch = st->epoch;
        }
    }
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_simplify_cfg(OptPipe *p, bool aggressive) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->cfg_epoch == st->epoch && st->cfg_aggr == aggressive) continue;
        if (pir_opt_simplify_cfg_ex(p->mod, &p->mod->funcs.data[fi], p->target, aggressive)) {
            st->epoch++;
            ch = true;
        }
        st->cfg_epoch = st->epoch;
        st->cfg_aggr  = aggressive;
    }
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_mem2reg(OptPipe *p, bool o3) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->m2r_epoch == st->epoch && st->m2r_o3 == o3) continue;
        if (pir_opt_mem2reg_ex(p->mod, &p->mod->funcs.data[fi], p->target, o3)) {
            st->epoch++;
            ch = true;
        } else {
            st->m2r_epoch = st->epoch;
            st->m2r_o3    = o3;
        }
    }
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_gvn_full(OptPipe *p, bool aggressive, bool o3, bool lower_divrem, bool reassoc_ptr64) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->gvn_epoch == st->epoch &&
            (st->gvn_aggr || !aggressive) && (st->gvn_o3 || !o3) &&
            (st->gvn_divrem || !lower_divrem) && (st->gvn_rptr64 || !reassoc_ptr64)) {
            continue;
        }
        if (pir_opt_gvn_full(p->mod, &p->mod->funcs.data[fi], p->target,
                             aggressive, o3, lower_divrem, reassoc_ptr64)) {
            st->epoch++;
            ch = true;
        } else {
            st->gvn_epoch  = st->epoch;
            st->gvn_aggr   = aggressive;
            st->gvn_o3     = o3;
            st->gvn_divrem = lower_divrem;
            st->gvn_rptr64 = reassoc_ptr64;
        }
    }
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_gvn_ex(OptPipe *p, bool aggressive, bool o3, bool lower_divrem) {
    return run_gvn_full(p, aggressive, o3, lower_divrem, false);
}

static bool run_gvn(OptPipe *p, bool aggressive, bool o3) {
    return run_gvn_full(p, aggressive, o3, true, false);
}

static bool run_licm_ex(OptPipe *p, bool allow_load_sr) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->licm_epoch == st->epoch && (st->licm_load_sr || !allow_load_sr)) continue;
        if (pir_opt_licm_ex(p->mod, &p->mod->funcs.data[fi], p->target, allow_load_sr)) {
            st->epoch++;
            ch = true;
        } else {
            st->licm_epoch   = st->epoch;
            st->licm_load_sr = allow_load_sr;
        }
    }
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_licm(OptPipe *p) {
    return run_licm_ex(p, false);
}

static bool run_loop_unswitch(OptPipe *p, bool o3, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->unsw_epoch == st->epoch) continue;
        if (pir_opt_loop_unswitch_ex(p->mod, &p->mod->funcs.data[fi], p->target, o3)) {
            st->epoch++;
            ch = true;
        } else {
            st->unsw_epoch = st->epoch;
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_dse(OptPipe *p, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->dse_epoch == st->epoch) continue;
        if (pir_opt_dse(p->mod, &p->mod->funcs.data[fi], p->target)) {
            st->epoch++;
            ch = true;
        } else {
            st->dse_epoch = st->epoch;
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_loop_vec(OptPipe *p, bool o3, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->lvec_epoch == st->epoch && st->lvec_o3 == o3) continue;
        if (pir_opt_loop_vec_ex(p->mod, &p->mod->funcs.data[fi], p->target, o3)) {
            st->epoch++;
            ch = true;
        } else {
            st->lvec_epoch = st->epoch;
            st->lvec_o3    = o3;
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_loop_rotate(OptPipe *p) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->lrot_epoch == st->epoch) continue;
        if (pir_opt_loop_rotate(p->mod, &p->mod->funcs.data[fi])) {
            st->epoch++;
            ch = true;
        } else {
            st->lrot_epoch = st->epoch;
        }
    }
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_loop_unroll(OptPipe *p, uint32_t max_trips, uint32_t max_insts,
                            bool allow_multiblock, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->unroll_epoch == st->epoch &&
            st->unroll_trips == max_trips && st->unroll_insts == max_insts &&
            st->unroll_mb == allow_multiblock) {
            continue;
        }
        if (pir_opt_loop_unroll_ex(p->mod, &p->mod->funcs.data[fi], p->target,
                                   max_trips, max_insts, allow_multiblock)) {
            st->epoch++;
            ch = true;
        } else {
            st->unroll_epoch = st->epoch;
            st->unroll_trips = max_trips;
            st->unroll_insts = max_insts;
            st->unroll_mb    = allow_multiblock;
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

static bool run_slp_vec(OptPipe *p, bool *changed_out) {
    pipe_ensure_fn_state(p);
    bool ch = false;
    for (uint32_t fi = 0u; fi < p->mod->funcs.len; ++fi) {
        if (!pipe_fn_eligible(p->mod, fi)) continue;
        OptFnState *st = &p->fn_st[fi];
        if (st->slp_epoch == st->epoch) continue;
        if (pir_opt_slp_vec(p->mod, &p->mod->funcs.data[fi], p->target)) {
            pir_fn_sanitize_dbg_refs(&p->mod->funcs.data[fi]);
            st->epoch++;
            ch = true;
        } else {
            st->slp_epoch = st->epoch;
        }
    }
    if (changed_out) *changed_out = ch;
    return verify_after_pass(p->mod, p->target, p->diag, ch);
}

/* Normalize C stdlib memcpy/memmove/memset calls that return their dst pointer:
 * replace any uses of the call result with dst and drop the result register so
 * SROA, DSE, and small-copy expansion see a uniform void-result call. */
static bool pir_opt_norm_mem_ret(PirModule *mod, PirFunction *fn) {
    uint32_t nv = fn->values.len;
    if (nv == 0u || fn->blocks.len == 0u) return false;
    PirValueId *alias = NULL;
    bool changed = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_CALL || ins->results[0] == PIR_INVALID_ID ||
                ins->results[0] >= nv || ins->unwind_lpad_id != 0u ||
                ins->operand_count != 4u) {
                continue;
            }
            PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
            if (mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE &&
                mk != PIR_STDLIB_MEM_MEMSET) {
                continue;
            }
            if (ins->operands[1].kind != PIR_OPER_VAL || ins->operands[1].u.val >= nv) continue;
            PirValueId dst_v = ins->operands[1].u.val;
            PirValueId rv    = ins->results[0];
            if (dst_v == rv || !pir_type_eq(fn->values.data[dst_v].type, fn->values.data[rv].type)) {
                continue;
            }
            if (!alias) {
                alias = (PirValueId *)malloc(nv * sizeof(PirValueId));
                if (!alias) abort();
                for (uint32_t v = 0u; v < nv; ++v) alias[v] = PIR_INVALID_ID;
            }
            alias[rv] = dst_v;
            ins->results[0]   = PIR_INVALID_ID;
            ins->result_count = 0u;
            fn->values.data[rv].def_inst  = PIR_INVALID_ID;
            fn->values.data[rv].def_block = PIR_INVALID_ID;
            changed = true;
        }
    }
    if (changed) {
        pir_fn_apply_val_alias(fn, alias, nv);
        pir_fn_sanitize_dbg_refs(fn);
    }
    free(alias);
    return changed;
}

static uint32_t opt_lowbit_align(uint64_t x) {
    if (x == 0u) return 64u;
    uint64_t lb = x & (UINT64_C(0) - x);
    return (lb > 64u) ? 64u : (uint32_t)lb;
}

static uint32_t opt_off_proven_align(const PirFunction *fn, PirOperand op, int depth) {
    if (depth > 6) return 1u;
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) return opt_lowbit_align(c);
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return 1u;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return 1u;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return opt_off_proven_align(fn, d->operands[0], depth + 1);
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
        return opt_off_proven_align(fn, d->operands[0], depth + 1);
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (pir_op_const_int(fn, d->operands[1], &sh)) {
            if (sh >= 6u) return 64u;
            uint32_t ba = opt_off_proven_align(fn, d->operands[0], depth + 1);
            uint32_t sa = ba << (uint32_t)sh;
            return (sa > 64u) ? 64u : sa;
        }
        return 1u;
    }
    if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
        uint32_t a0 = opt_off_proven_align(fn, d->operands[0], depth + 1);
        uint32_t a1 = opt_off_proven_align(fn, d->operands[1], depth + 1);
        uint32_t p  = a0 * a1;
        return (p > 64u) ? 64u : p;
    }
    if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u) {
        uint32_t a0 = opt_off_proven_align(fn, d->operands[0], depth + 1);
        uint32_t a1 = opt_off_proven_align(fn, d->operands[1], depth + 1);
        return (a0 < a1) ? a0 : a1;
    }
    return 1u;
}

static uint32_t opt_ptr_proven_align(const PirModule *mod, const PirFunction *fn,
                                     PirOperand op, int depth) {
    if (depth > 8 || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return 1u;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return 1u;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_ALLOCA_PTR) {
        return d->align > 0u ? d->align : 1u;
    }
    if (d->op == PIR_OP_ADDR && d->operand_count >= 1u && d->operands[0].kind == PIR_OPER_SYM) {
        const char *nm = d->operands[0].u.sym.name;
        for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->name && nm && strcmp(g->name, nm) == 0) {
                return g->align > 0u ? g->align : 1u;
            }
        }
        return 1u;
    }
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return opt_ptr_proven_align(mod, fn, d->operands[0], depth + 1);
    }
    if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
        uint32_t ba = opt_ptr_proven_align(mod, fn, d->operands[0], depth + 1);
        uint32_t oa = opt_off_proven_align(fn, d->operands[1], depth + 1);
        return (ba < oa) ? ba : oa;
    }
    return 1u;
}

/* Return true iff every use of `base_val` (and ptr_add derivations) in `fn` is
 * a non-ptr scalar load/store or stdlib memcpy/memmove/memset (never escapes and
 * never loads/stores a `ptr` provenance value). */
static bool opt_alloca_proven_nonptr(const PirModule *mod, const PirFunction *fn,
                                     PirValueId alloca_v) {
    uint32_t nv = fn->values.len;
    if (alloca_v >= nv) return false;
    uint8_t *derived = (uint8_t *)calloc(nv, sizeof(uint8_t));
    if (!derived) abort();
    derived[alloca_v] = 1u;

    for (uint32_t pass = 0u; pass < 6u; ++pass) {
        bool ch = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY) &&
                    ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nv && derived[ins->operands[0].u.val] &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv &&
                    !derived[ins->results[0]]) {
                    derived[ins->results[0]] = 1u;
                    ch = true;
                }
            }
        }
        if (!ch) break;
    }

    bool ok = true;
    for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && ok; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv &&
                        derived[bt->args[a].u.val]) {
                        ok = false;
                        break;
                    }
                }
            }
            if (!ok) break;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nv ||
                    !derived[ins->operands[k].u.val]) {
                    continue;
                }
                if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY) && k == 0u) {
                    continue;
                }
                if (ins->op == PIR_OP_LOAD && k == 0u &&
                    !(ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR)) {
                    continue;
                }
                if (ins->op == PIR_OP_STORE && k == 1u &&
                    !(ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR)) {
                    continue;
                }
                if (ins->op == PIR_OP_CALL && (k == 1u || k == 2u)) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                    if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                         (mk == PIR_STDLIB_MEM_MEMSET && k == 1u)) &&
                        (k != 1u || ins->results[0] == PIR_INVALID_ID)) {
                        continue;
                    }
                }
                ok = false;
                break;
            }
        }
    }
    free(derived);
    return ok;
}

/* Return true iff `g` is an internal global with no pointer initializers that never
 * escapes and is never loaded/stored as `ptr` anywhere in the module. */
static bool opt_global_proven_nonptr(const PirModule *mod, uint32_t gid) {
    if (gid >= mod->globals.len) return false;
    const PirGlobal *g = &mod->globals.data[gid];
    if (g->linkage != PIR_LINK_INTERNAL || !g->name) return false;
    for (uint32_t i = 0u; i < g->item_count; ++i) {
        if (g->items[i].kind == PIR_GITEM_RELOC || g->items[i].kind == PIR_GITEM_REL32) return false;
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        if (!f->is_defined) continue;
        for (uint32_t b = 0u; b < f->blocks.len; ++b) {
            const PirBlock *blk = &f->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &f->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_ADDR && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_SYM &&
                    ins->operands[0].u.sym.name &&
                    strcmp(ins->operands[0].u.sym.name, g->name) == 0) {
                    if (ins->results[0] == PIR_INVALID_ID ||
                        !opt_alloca_proven_nonptr(mod, f, ins->results[0])) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool opt_ptr_proven_nonptr(const PirModule *mod, const PirFunction *fn,
                                  PirOperand op, int depth) {
    if (depth > 8 || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_ALLOCA_PTR) {
        return opt_alloca_proven_nonptr(mod, fn, op.u.val);
    }
    if (d->op == PIR_OP_ADDR && d->operand_count >= 1u && d->operands[0].kind == PIR_OPER_SYM &&
        d->operands[0].u.sym.name) {
        for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->name && strcmp(g->name, d->operands[0].u.sym.name) == 0) {
                return opt_global_proven_nonptr(mod, gi);
            }
        }
        return false;
    }
    if ((d->op == PIR_OP_PTR_ADD || d->op == PIR_OP_COPY) && d->operand_count >= 1u) {
        return opt_ptr_proven_nonptr(mod, fn, d->operands[0], depth + 1);
    }
    return false;
}

static PirType opt_chunk_int_type(uint32_t csz) {
    return pir_type_scalar(csz == 8u ? PIR_SCALAR_I64 :
                           csz == 4u ? PIR_SCALAR_I32 :
                           csz == 2u ? PIR_SCALAR_I16 : PIR_SCALAR_I8);
}

static PirOperand opt_emit_offset_ptr(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      PirInstIdVec *out, PirOperand base_op, uint64_t off,
                                      PirType idx_ty, const char *name,
                                      uint32_t sline, uint32_t sloc) {
    if (off == 0u) return base_op;
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirValueId pv = pir_fn_new_val(mod, fn, name, ptr_ty, b, PIR_INVALID_ID, 0u);
    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
    pa.operand_count = 2u;
    pa.operands      = pir_alloc_ops(mod, 2u);
    pa.operands[0]   = base_op;
    pa.operands[1]   = pir_op_imm_i(off, false, idx_ty);
    pa.results[0]    = pv;
    pir_fn_append_inst(fn, out, pa);
    return pir_op_val(pv, ptr_ty);
}

static PirValueId opt_emit_offset_load(PirModule *mod, PirFunction *fn, PirBlockId b,
                                       PirInstIdVec *out, PirOperand base_op, uint64_t off,
                                       PirType cty, PirType idx_ty, uint32_t align,
                                       const char *ptr_name, const char *val_name,
                                       uint32_t sline, uint32_t sloc) {
    PirOperand ptr = opt_emit_offset_ptr(mod, fn, b, out, base_op, off, idx_ty,
                                         ptr_name, sline, sloc);
    PirValueId lv = pir_fn_new_val(mod, fn, val_name, cty, b, PIR_INVALID_ID, 0u);
    PirInst ld = pir_make_inst(PIR_OP_LOAD, cty, sline, sloc);
    ld.align         = align > 0u ? align : 1u;
    ld.operand_count = 1u;
    ld.operands      = pir_alloc_ops(mod, 1u);
    ld.operands[0]   = ptr;
    ld.results[0]    = lv;
    pir_fn_append_inst(fn, out, ld);
    return lv;
}

static void opt_emit_offset_store(PirModule *mod, PirFunction *fn, PirBlockId b,
                                  PirInstIdVec *out, PirOperand base_op, uint64_t off,
                                  PirValueId val, PirType cty, PirType idx_ty, uint32_t align,
                                  const char *ptr_name, uint32_t sline, uint32_t sloc) {
    PirOperand ptr = opt_emit_offset_ptr(mod, fn, b, out, base_op, off, idx_ty,
                                         ptr_name, sline, sloc);
    PirInst st = pir_make_inst(PIR_OP_STORE, cty, sline, sloc);
    st.align         = align > 0u ? align : 1u;
    st.operand_count = 2u;
    st.operands      = pir_alloc_ops(mod, 2u);
    st.operands[0]   = pir_op_val(val, cty);
    st.operands[1]   = ptr;
    pir_fn_append_inst(fn, out, st);
}

/* Trace `op` through constant-offset ptr_add/copy to an entry alloca, and mark
 * relative field boundaries [0..nb] in `*bnd_mask` for all non-volatile scalar
 * loads/stores touching that alloca within `[base_off, base_off + nb)`. */
static void opt_collect_alloca_copy_bounds(const PirFunction *fn, PirOperand op,
                                           uint64_t nb, uint8_t ptr_bytes,
                                           uint64_t *bnd_mask) {
    if (nb == 0u || nb > 32u) return;
    int64_t base_off = 0;
    PirValueId alloca_v = PIR_INVALID_ID;
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_ALLOCA_PTR) {
            alloca_v = op.u.val;
            break;
        }
        if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
            int64_t delta = 0;
            if (!pir_op_const_i64(fn, d->operands[1], &delta)) return;
            if ((delta > 0 && base_off > INT64_MAX - delta) ||
                (delta < 0 && base_off < INT64_MIN - delta)) {
                return;
            }
            base_off += delta;
            op = d->operands[0];
            continue;
        }
        return;
    }
    if (alloca_v == PIR_INVALID_ID || base_off < 0 ||
        base_off > INT64_MAX - (int64_t)nb) {
        return;
    }
    int64_t end_off = base_off + (int64_t)nb;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            PirOperand pop;
            if (ins->op == PIR_OP_LOAD && (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                ins->operand_count >= 1u) {
                pop = ins->operands[0];
            } else if (ins->op == PIR_OP_STORE && (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                       ins->operand_count == 2u) {
                pop = ins->operands[1];
            } else {
                continue;
            }
            if (!pir_type_is_ssa(ins->ty)) continue;
            uint32_t sz = pir_type_bits(ins->ty, ptr_bytes) / 8u;
            if (sz == 0u) continue;

            int64_t poff = 0;
            bool match = false;
            for (int depth = 0; depth < 8; ++depth) {
                if (pop.kind != PIR_OPER_VAL || pop.u.val >= fn->values.len) break;
                if (pop.u.val == alloca_v) { match = true; break; }
                PirInstId did = fn->values.data[pop.u.val].def_inst;
                if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
                const PirInst *d = &fn->insts.data[did];
                if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
                    pop = d->operands[0];
                    continue;
                }
                if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
                    int64_t delta = 0;
                    if (!pir_op_const_i64(fn, d->operands[1], &delta)) break;
                    if ((delta > 0 && poff > INT64_MAX - delta) ||
                        (delta < 0 && poff < INT64_MIN - delta)) {
                        break;
                    }
                    poff += delta;
                    pop = d->operands[0];
                    continue;
                }
                break;
            }
            if (!match || poff > INT64_MAX - (int64_t)sz) continue;
            int64_t pend = poff + (int64_t)sz;
            if (pend <= base_off || poff >= end_off) continue;
            if (poff >= base_off && poff < end_off) {
                *bnd_mask |= (UINT64_C(1) << (uint64_t)(poff - base_off));
            }
            if (pend > base_off && pend <= end_off) {
                *bnd_mask |= (UINT64_C(1) << (uint64_t)(pend - base_off));
            }
        }
    }
}

/* Expand remaining small constant-size memcpy/memmove calls (after SROA has already
 * handled local-alloca copies) into inline scalar loads followed by scalar stores.
 * Loading all chunks before storing preserves exact memmove overlap semantics, and
 * chunk widths respect proven alignment on strict-alignment targets (e.g. Cortex-M0, RV32).
 * To preserve PIR pointer/stacksave token provenance, chunks of width >= ptr_bytes are
 * only emitted when either source or destination is proven pointer-free. */
static bool pir_opt_expand_small_mem_copies_ex(PirModule *mod, PirFunction *fn,
                                               const PirTargetSpec *target,
                                               bool defer_unaligned_struct) {
    if (!target || fn->blocks.len == 0u) return false;
    uint32_t ptr_bytes = target->ptr_bytes;
    uint32_t max_int_bytes = (target->caps.max_int_bits > 0u) ? (target->caps.max_int_bits / 8u) : 8u;
    uint32_t max_word = (max_int_bytes < ptr_bytes) ? max_int_bytes : ptr_bytes;
    if (max_word > 8u) max_word = 8u;
    if (max_word == 0u) max_word = 1u;
    uint64_t max_bytes = (max_word >= 4u) ? 32u : 8u;
    uint32_t max_chunks = 8u;

    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar((uint8_t)ptr_bytes));
    bool any = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        bool blk_has = false;
        uint32_t ninst = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < ninst; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op == PIR_OP_CALL && ins->results[1] == PIR_INVALID_ID &&
                ins->unwind_lpad_id == 0u && ins->operand_count == 4u) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                uint64_t nb = 0u;
                if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                    pir_op_const_int(fn, ins->operands[3], &nb) && nb > 0u && nb <= max_bytes) {
                    blk_has = true;
                    break;
                }
            }
        }
        if (!blk_has) continue;

        PirInstIdVec out = {NULL, 0u, 0u};
        for (uint32_t j = 0u; j < ninst; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst copy = fn->insts.data[iid];
            uint64_t nb = 0u;
            PirStdlibMemKind mk = (copy.op == PIR_OP_CALL && copy.results[1] == PIR_INVALID_ID &&
                                   copy.unwind_lpad_id == 0u && copy.operand_count == 4u)
                                  ? pir_call_stdlib_mem_kind(mod, &copy) : PIR_STDLIB_MEM_NONE;
            if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                pir_op_const_int(fn, copy.operands[3], &nb) && nb > 0u && nb <= max_bytes &&
                copy.operands[1].kind == PIR_OPER_VAL && copy.operands[2].kind == PIR_OPER_VAL &&
                fn->values.data[copy.operands[1].u.val].type.addrspace == 0u &&
                fn->values.data[copy.operands[2].u.val].type.addrspace == 0u) {
                bool prov_ok = (nb < ptr_bytes) ||
                               opt_ptr_proven_nonptr(mod, fn, copy.operands[2], 0) ||
                               opt_ptr_proven_nonptr(mod, fn, copy.operands[1], 0);
                if (!prov_ok) {
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }
                uint32_t dal = opt_ptr_proven_align(mod, fn, copy.operands[1], 0);
                uint32_t sal = opt_ptr_proven_align(mod, fn, copy.operands[2], 0);
                uint32_t min_al = (dal < sal) ? dal : sal;
                uint32_t eff_al = target->caps.has_fast_unaligned ? max_word : min_al;
                if (eff_al > max_word) eff_al = max_word;
                if (eff_al == 0u) eff_al = 1u;
                /* Pre-inline, defer unaligned >= 4B struct copies (e.g. sret %__retbuf)
                 * so post-inline known-aligned allocas expand into word loads/stores. */
                if (defer_unaligned_struct && max_word >= 4u && nb >= 4u && eff_al < 4u) {
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }

                /* Plan chunk offsets and sizes respecting observed local-alloca field
                 * boundaries (avoiding mixed-width STLF/SROA collisions such as i32 +
                 * 4B tail padding); fall back to greedy chunking if > max_chunks. */
                uint64_t bnd_mask = (UINT64_C(1) << 0u) | (UINT64_C(1) << nb);
                opt_collect_alloca_copy_bounds(fn, copy.operands[1], nb, (uint8_t)ptr_bytes, &bnd_mask);
                opt_collect_alloca_copy_bounds(fn, copy.operands[2], nb, (uint8_t)ptr_bytes, &bnd_mask);

                uint64_t offs[8];
                uint32_t cszs[8];
                uint32_t nchunks = 0u;
                bool ok = false;
                for (int cpass = 0; cpass < 2 && !ok; ++cpass) {
                    uint64_t mask = (cpass == 0)
                                    ? bnd_mask
                                    : ((UINT64_C(1) << 0u) | (UINT64_C(1) << nb));
                    if (cpass == 1 && bnd_mask == mask) break;
                    nchunks = 0u;
                    uint64_t off = 0u;
                    ok = true;
                    while (off < nb) {
                        if (nchunks >= max_chunks) { ok = false; break; }
                        uint64_t next_bnd = off + 1u;
                        while (next_bnd < nb && ((mask >> next_bnd) & UINT64_C(1)) == 0u) {
                            next_bnd++;
                        }
                        uint64_t rem = next_bnd - off;
                        uint32_t csz = 1u;
                        if (rem >= 8u && eff_al >= 8u) csz = 8u;
                        else if (rem >= 4u && eff_al >= 4u) csz = 4u;
                        else if (rem >= 2u && eff_al >= 2u) csz = 2u;
                        offs[nchunks] = off;
                        cszs[nchunks] = csz;
                        nchunks++;
                        off += csz;
                    }
                }
                if (ok && nchunks > 0u) {
                    PirOperand dst_op = copy.operands[1];
                    PirOperand src_op = copy.operands[2];
                    pir_op_strip_call_meta(&dst_op);
                    pir_op_strip_call_meta(&src_op);
                    uint32_t sline = copy.src_line, sloc = copy.loc_idx;

                    if (mk == PIR_STDLIB_MEM_MEMCPY) {
                        /* Non-overlapping memcpy: interleave load/store to keep register pressure at 1. */
                        for (uint32_t k = 0u; k < nchunks; ++k) {
                            uint32_t csz = cszs[k];
                            PirType cty  = opt_chunk_int_type(csz);
                            uint32_t lal  = (sal < csz) ? sal : csz;
                            uint32_t stal = (dal < csz) ? dal : csz;
                            PirValueId lv = opt_emit_offset_load(mod, fn, b, &out, src_op, offs[k],
                                                                 cty, idx_ty, lal, "imc_s", "imc_v",
                                                                 sline, sloc);
                            opt_emit_offset_store(mod, fn, b, &out, dst_op, offs[k], lv,
                                                  cty, idx_ty, stal, "imc_d", sline, sloc);
                        }
                    } else {
                        PirValueId vals[8];
                        PirType    ctys[8];

                        for (uint32_t k = 0u; k < nchunks; ++k) {
                            uint32_t csz = cszs[k];
                            ctys[k] = opt_chunk_int_type(csz);
                            uint32_t lal = (sal < csz) ? sal : csz;
                            vals[k] = opt_emit_offset_load(mod, fn, b, &out, src_op, offs[k],
                                                           ctys[k], idx_ty, lal, "imc_s", "imc_v",
                                                           sline, sloc);
                        }
                        for (uint32_t k = 0u; k < nchunks; ++k) {
                            uint32_t csz  = cszs[k];
                            uint32_t stal = (dal < csz) ? dal : csz;
                            opt_emit_offset_store(mod, fn, b, &out, dst_op, offs[k], vals[k],
                                                  ctys[k], idx_ty, stal, "imc_d", sline, sloc);
                        }
                    }
                    if (copy.results[0] != PIR_INVALID_ID) {
                        (void)pir_emit_materialize_op(mod, fn, b, &out, copy.results[0], "imc_r",
                                                      ptr_ty, dst_op, sline, sloc);
                    }
                    any = true;
                    continue;
                }
            }
            PIR_VEC_PUSH(&out, iid);
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = out;
    }
    return any;
}

static bool opt_val_only_eq_ne_zero(const PirFunction *fn, PirValueId rv) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            bool uses = false;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == rv) {
                    uses = true;
                    break;
                }
            }
            if (uses) {
                if ((ins->op != PIR_OP_CMP_EQ && ins->op != PIR_OP_CMP_NE) ||
                    ins->operand_count != 2u) {
                    return false;
                }
                uint64_t zc = 1u;
                bool ok_z = false;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == rv &&
                    pir_op_const_int(fn, ins->operands[1], &zc) && zc == 0u) {
                    ok_z = true;
                } else if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == rv &&
                           pir_op_const_int(fn, ins->operands[0], &zc) && zc == 0u) {
                    ok_z = true;
                }
                if (!ok_z) return false;
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val == rv) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool pir_opt_expand_small_memcmp(PirModule *mod, PirFunction *fn,
                                        const PirTargetSpec *target) {
    if (!target || fn->blocks.len == 0u) return false;
    uint32_t ptr_bytes = target->ptr_bytes;
    uint32_t max_int_bytes = (target->caps.max_int_bits > 0u) ? (target->caps.max_int_bits / 8u) : 8u;
    uint32_t max_word = (max_int_bytes < ptr_bytes) ? max_int_bytes : ptr_bytes;
    if (max_word > 8u) max_word = 8u;
    if (max_word == 0u) max_word = 1u;
    uint64_t max_bytes = (max_word >= 4u) ? 16u : 4u;

    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar((uint8_t)ptr_bytes));
    PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirType i8_ty  = pir_type_scalar(PIR_SCALAR_I8);
    bool any = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        bool blk_has = false;
        uint32_t ninst = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < ninst; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            uint64_t nb = 0u;
            if (ins->op == PIR_OP_CALL && ins->unwind_lpad_id == 0u && ins->operand_count == 4u &&
                ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID &&
                pir_call_stdlib_mem_kind(mod, ins) == PIR_STDLIB_MEM_MEMCMP &&
                pir_op_const_int(fn, ins->operands[3], &nb) && nb <= max_bytes) {
                blk_has = true;
                break;
            }
        }
        if (!blk_has) continue;

        PirInstIdVec out = {NULL, 0u, 0u};
        for (uint32_t j = 0u; j < ninst; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst copy = fn->insts.data[iid];
            uint64_t nb = 0u;
            if (copy.op == PIR_OP_CALL && copy.unwind_lpad_id == 0u && copy.operand_count == 4u &&
                copy.results[0] != PIR_INVALID_ID && copy.results[1] == PIR_INVALID_ID &&
                pir_call_stdlib_mem_kind(mod, &copy) == PIR_STDLIB_MEM_MEMCMP &&
                pir_op_const_int(fn, copy.operands[3], &nb) && nb <= max_bytes &&
                copy.operands[1].kind == PIR_OPER_VAL && copy.operands[2].kind == PIR_OPER_VAL &&
                fn->values.data[copy.operands[1].u.val].type.addrspace == 0u &&
                fn->values.data[copy.operands[2].u.val].type.addrspace == 0u) {
                PirValueId rv = copy.results[0];
                uint32_t sline = copy.src_line, sloc = copy.loc_idx;
                PirOperand a_op = copy.operands[1];
                PirOperand b_op = copy.operands[2];
                pir_op_strip_call_meta(&a_op);
                pir_op_strip_call_meta(&b_op);

                if (nb == 0u) {
                    PirInst ci = pir_make_inst(PIR_OP_CONST, i32_ty, sline, sloc);
                    ci.operand_count = 1u;
                    ci.operands      = pir_alloc_ops(mod, 1u);
                    ci.operands[0]   = pir_op_imm_i(0u, false, i32_ty);
                    ci.results[0]    = rv;
                    pir_fn_append_inst(fn, &out, ci);
                    any = true;
                    continue;
                }
                if (nb == 1u) {
                    PirValueId la = pir_fn_new_val(mod, fn, "mc_a", i8_ty, b, PIR_INVALID_ID, 0u);
                    PirInst lda = pir_make_inst(PIR_OP_LOAD, i8_ty, sline, sloc);
                    lda.align = 1u; lda.operand_count = 1u;
                    lda.operands = pir_alloc_ops(mod, 1u); lda.operands[0] = a_op; lda.results[0] = la;
                    pir_fn_append_inst(fn, &out, lda);

                    PirValueId lb = pir_fn_new_val(mod, fn, "mc_b", i8_ty, b, PIR_INVALID_ID, 0u);
                    PirInst ldb = pir_make_inst(PIR_OP_LOAD, i8_ty, sline, sloc);
                    ldb.align = 1u; ldb.operand_count = 1u;
                    ldb.operands = pir_alloc_ops(mod, 1u); ldb.operands[0] = b_op; ldb.results[0] = lb;
                    pir_fn_append_inst(fn, &out, ldb);

                    PirValueId za = pir_fn_new_val(mod, fn, "mc_za", i32_ty, b, PIR_INVALID_ID, 0u);
                    PirInst zia = pir_make_inst(PIR_OP_ZEXT, i32_ty, sline, sloc);
                    zia.operand_count = 1u; zia.operands = pir_alloc_ops(mod, 1u);
                    zia.operands[0] = pir_op_val(la, i8_ty); zia.results[0] = za;
                    pir_fn_append_inst(fn, &out, zia);

                    PirValueId zb = pir_fn_new_val(mod, fn, "mc_zb", i32_ty, b, PIR_INVALID_ID, 0u);
                    PirInst zib = pir_make_inst(PIR_OP_ZEXT, i32_ty, sline, sloc);
                    zib.operand_count = 1u; zib.operands = pir_alloc_ops(mod, 1u);
                    zib.operands[0] = pir_op_val(lb, i8_ty); zib.results[0] = zb;
                    pir_fn_append_inst(fn, &out, zib);

                    PirInst sub = pir_make_inst(PIR_OP_SUB, i32_ty, sline, sloc);
                    sub.operand_count = 2u; sub.operands = pir_alloc_ops(mod, 2u);
                    sub.operands[0] = pir_op_val(za, i32_ty);
                    sub.operands[1] = pir_op_val(zb, i32_ty);
                    sub.results[0]  = rv;
                    pir_fn_append_inst(fn, &out, sub);
                    any = true;
                    continue;
                }
                if (opt_val_only_eq_ne_zero(fn, rv)) {
                    uint32_t aal = opt_ptr_proven_align(mod, fn, a_op, 0);
                    uint32_t bal = opt_ptr_proven_align(mod, fn, b_op, 0);
                    uint32_t min_al = (aal < bal) ? aal : bal;
                    uint32_t eff_al = target->caps.has_fast_unaligned ? max_word : min_al;
                    if (eff_al > max_word) eff_al = max_word;
                    if (eff_al == 0u) eff_al = 1u;

                    uint64_t offs[4];
                    uint32_t cszs[4];
                    uint32_t nchunks = 0u;
                    bool ok = true;
                    /* Overlapping-tail pair when unaligned word loads are fast. */
                    if (target->caps.has_fast_unaligned && nb > 4u && nb < 8u && max_word >= 4u) {
                        offs[0] = 0u;       cszs[0] = 4u;
                        offs[1] = nb - 4u;  cszs[1] = 4u;
                        nchunks = 2u;
                    } else if (target->caps.has_fast_unaligned && nb > 8u && nb < 16u && max_word >= 8u) {
                        offs[0] = 0u;       cszs[0] = 8u;
                        offs[1] = nb - 8u;  cszs[1] = 8u;
                        nchunks = 2u;
                    } else if (target->caps.has_fast_unaligned && nb == 3u && max_word >= 2u) {
                        offs[0] = 0u;       cszs[0] = 2u;
                        offs[1] = 1u;       cszs[1] = 2u;
                        nchunks = 2u;
                    } else {
                        uint64_t off = 0u;
                        while (off < nb) {
                            if (nchunks >= 4u) { ok = false; break; }
                            uint64_t rem = nb - off;
                            uint32_t csz = 1u;
                            if (rem >= 8u && eff_al >= 8u) csz = 8u;
                            else if (rem >= 4u && eff_al >= 4u) csz = 4u;
                            else if (rem >= 2u && eff_al >= 2u) csz = 2u;
                            offs[nchunks] = off;
                            cszs[nchunks] = csz;
                            nchunks++;
                            off += csz;
                        }
                    }
                    if (ok && nchunks > 0u) {
                        bool use_i64 = false;
                        for (uint32_t k = 0u; k < nchunks; ++k) {
                            if (cszs[k] == 8u) use_i64 = true;
                        }
                        PirType acc_ty = use_i64 ? i64_ty : i32_ty;
                        PirValueId acc = PIR_INVALID_ID;
                        for (uint32_t k = 0u; k < nchunks; ++k) {
                            uint32_t csz = cszs[k];
                            PirType cty  = opt_chunk_int_type(csz);
                            uint32_t la_al = (aal < csz) ? aal : csz;
                            uint32_t lb_al = (bal < csz) ? bal : csz;
                            PirValueId va = opt_emit_offset_load(mod, fn, b, &out, a_op, offs[k],
                                                                 cty, idx_ty, la_al, "mc_pa", "mc_va",
                                                                 sline, sloc);
                            PirValueId vb = opt_emit_offset_load(mod, fn, b, &out, b_op, offs[k],
                                                                 cty, idx_ty, lb_al, "mc_pb", "mc_vb",
                                                                 sline, sloc);

                            PirValueId xr = pir_fn_new_val(mod, fn, "mc_xr", cty, b, PIR_INVALID_ID, 0u);
                            PirInst xri = pir_make_inst(PIR_OP_XOR, cty, sline, sloc);
                            xri.operand_count = 2u; xri.operands = pir_alloc_ops(mod, 2u);
                            xri.operands[0] = pir_op_val(va, cty); xri.operands[1] = pir_op_val(vb, cty);
                            xri.results[0] = xr;
                            pir_fn_append_inst(fn, &out, xri);

                            PirValueId wr = xr;
                            if (!pir_type_eq(cty, acc_ty)) {
                                wr = pir_fn_new_val(mod, fn, "mc_wr", acc_ty, b, PIR_INVALID_ID, 0u);
                                PirInst zi = pir_make_inst(PIR_OP_ZEXT, acc_ty, sline, sloc);
                                zi.operand_count = 1u; zi.operands = pir_alloc_ops(mod, 1u);
                                zi.operands[0] = pir_op_val(xr, cty); zi.results[0] = wr;
                                pir_fn_append_inst(fn, &out, zi);
                            }
                            if (acc == PIR_INVALID_ID) {
                                acc = wr;
                            } else {
                                PirValueId na = pir_fn_new_val(mod, fn, "mc_or", acc_ty, b, PIR_INVALID_ID, 0u);
                                PirInst oi = pir_make_inst(PIR_OP_OR, acc_ty, sline, sloc);
                                oi.operand_count = 2u; oi.operands = pir_alloc_ops(mod, 2u);
                                oi.operands[0] = pir_op_val(acc, acc_ty); oi.operands[1] = pir_op_val(wr, acc_ty);
                                oi.results[0] = na;
                                pir_fn_append_inst(fn, &out, oi);
                                acc = na;
                            }
                        }
                        if (!use_i64) {
                            PirInst cp = pir_make_inst(PIR_OP_COPY, i32_ty, sline, sloc);
                            cp.operand_count = 1u; cp.operands = pir_alloc_ops(mod, 1u);
                            cp.operands[0] = pir_op_val(acc, i32_ty); cp.results[0] = rv;
                            pir_fn_append_inst(fn, &out, cp);
                        } else {
                            PirValueId nz = pir_fn_new_val(mod, fn, "mc_nz", i8_ty, b, PIR_INVALID_ID, 0u);
                            PirInst cmp = pir_make_inst(PIR_OP_CMP_NE, i64_ty, sline, sloc);
                            cmp.operand_count = 2u; cmp.operands = pir_alloc_ops(mod, 2u);
                            cmp.operands[0] = pir_op_val(acc, i64_ty);
                            cmp.operands[1] = pir_op_imm_i(0u, false, i64_ty);
                            cmp.results[0] = nz;
                            pir_fn_append_inst(fn, &out, cmp);

                            PirInst zi = pir_make_inst(PIR_OP_ZEXT, i32_ty, sline, sloc);
                            zi.operand_count = 1u; zi.operands = pir_alloc_ops(mod, 1u);
                            zi.operands[0] = pir_op_val(nz, i8_ty); zi.results[0] = rv;
                            pir_fn_append_inst(fn, &out, zi);
                        }
                        any = true;
                        continue;
                    }
                }
            }
            PIR_VEC_PUSH(&out, iid);
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = out;
    }
    return any;
}

static bool pir_opt_expand_small_mem_copies_pre(PirModule *mod, PirFunction *fn,
                                                const PirTargetSpec *target) {
    bool c = pir_opt_expand_small_mem_copies_ex(mod, fn, target, true);
    if (pir_opt_expand_small_memcmp(mod, fn, target)) c = true;
    return c;
}

static bool pir_opt_expand_small_mem_copies(PirModule *mod, PirFunction *fn,
                                            const PirTargetSpec *target) {
    bool c = pir_opt_expand_small_mem_copies_ex(mod, fn, target, false);
    if (pir_opt_expand_small_memcmp(mod, fn, target)) c = true;
    return c;
}

static bool opt_is_sinkable_const_addr(const PirModule *mod, const PirInst *ins) {
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
    if (ins->op == PIR_OP_CONST) return true;
    if (ins->op == PIR_OP_ADDR && ins->operand_count >= 1u &&
        ins->operands[0].kind == PIR_OPER_SYM) {
        const char *nm = ins->operands[0].u.sym.name;
        for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->name && nm && strcmp(g->name, nm) == 0) {
                return g->seg != PIR_GSEG_TLS;
            }
        }
        return true;
    }
    return false;
}

static PirBlockId opt_dom_lca(const PirDom *dom, PirBlockId a, PirBlockId b) {
    if (a == PIR_INVALID_ID) return b;
    if (b == PIR_INVALID_ID) return a;
    if (a == b) return a;
    while (a != b) {
        if (pir_dom_dominates(dom, a, b)) return a;
        if (pir_dom_dominates(dom, b, a)) return b;
        PirBlockId pa = dom->idom[a];
        if (pa == a || pa == PIR_INVALID_ID) return 0u;
        a = pa;
    }
    return a;
}

static void opt_insert_before_term(PirFunction *fn, PirBlockId b, PirInstId iid) {
    PirInstIdVec *v = &fn->blocks.data[b].insts;
    PIR_VEC_PUSH(v, iid);
    if (v->len >= 2u) {
        PirInstId term = v->data[v->len - 2u];
        v->data[v->len - 2u] = iid;
        v->data[v->len - 1u] = term;
    }
}

static bool opt_ptr_disp_fits_mem(const PirTargetSpec *target, int64_t off,
                                  const PirInst *u) {
    uint8_t ptr_b = target ? target->ptr_bytes : 8u;
    uint32_t mem_bytes = pir_type_bits(u->ty, ptr_b) / 8u;
    bool is_fp = pir_type_is_float(u->ty) || u->ty.kind == PIR_TYPE_VECTOR;
    uint16_t as = (u->op == PIR_OP_STORE && u->operand_count >= 2u)
                  ? u->operands[1].type.addrspace
                  : (u->operand_count >= 1u ? u->operands[0].type.addrspace : 0u);
    return pir_target_mem_disp_fits(target, off, mem_bytes, is_fp, u->align, as);
}

static bool opt_is_small_const_ptr_add(const PirInst *ins, int64_t *out_off) {
    int64_t off = 0;
    if (ins->results[0] == PIR_INVALID_ID || !pir_ptr_add_const_offset(ins, &off)) {
        return false;
    }
    if (off < -(INT64_C(1) << 28) || off > (INT64_C(1) << 28)) return false;
    *out_off = off;
    return true;
}

static bool opt_ptr_use_is_free_fold(const PirTargetSpec *target, const PirInst *u,
                                     uint32_t op_idx, int64_t off) {
    if (u->op == PIR_OP_LOAD && op_idx == 0u) {
        return opt_ptr_disp_fits_mem(target, off, u);
    }
    if (u->op == PIR_OP_STORE && op_idx == 1u) {
        return opt_ptr_disp_fits_mem(target, off, u);
    }
    if (u->op == PIR_OP_PTR_ADD && op_idx == 0u && u->operand_count == 2u) {
        bool has_bid = pir_target_has_base_index_disp_mem(target);
        int64_t off2 = 0;
        if (opt_is_small_const_ptr_add(u, &off2)) {
            if ((off2 > 0 && off > INT64_MAX - off2) ||
                (off2 < 0 && off < INT64_MIN - off2)) {
                return false;
            }
            int64_t sum = off + off2;
            return (sum >= -2048 && sum <= 2047) ||
                   (has_bid && sum >= -(INT64_C(1) << 28) && sum <= (INT64_C(1) << 28));
        }
        return has_bid;
    }
    return false;
}

/* Shrink live ranges of pure const/addr and free-displacement ptr_add(base, small_imm)
 * definitions late in the pipeline:
 *   1. Sink each const/addr to the dominator-tree LCA of its uses (never increasing loop depth),
 *      and sink all-foldable ptr_add(base, small_imm) directly to its use LCA (including into
 *      loop blocks, since the displacement folds for free and eliminates a cross-loop register).
 *   2. For loops with a unique dominating preheader, localize cross-loop const/addr values into
 *      the preheader, and localize cross-loop ptr_add(base, small_imm) values whose in-loop uses
 *      are all free-fold memory accesses (and whose base is already live in the loop) directly
 *      into their in-loop use LCA. */
static bool pir_opt_sink_const_addr(PirModule *mod, PirFunction *fn,
                                    const PirTargetSpec *target) {
    uint32_t nb = fn->blocks.len;
    uint32_t nv = fn->values.len;
    if (nb < 2u || nv == 0u) return false;

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    PirDom dom;
    pir_dom_build(&dom, &cfg);
    PirLoopInfo li;
    pir_loops_build(&li, &cfg, &dom);

    uint32_t *ldepth = (uint32_t *)calloc(nb, sizeof(uint32_t));
    PirBlockId *use_lca = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    uint8_t *pa_all_fold = (uint8_t *)calloc(nv, sizeof(uint8_t));
    if (!ldepth || !use_lca || !pa_all_fold) abort();
    for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
        const PirLoop *lp = &li.loops.data[lx];
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            if (b < nb) ldepth[b]++;
        }
    }
    for (uint32_t v = 0u; v < nv; ++v) {
        use_lca[v] = PIR_INVALID_ID;
        PirInstId did = fn->values.data[v].def_inst;
        int64_t off = 0;
        if (did != PIR_INVALID_ID && did < fn->insts.len &&
            opt_is_small_const_ptr_add(&fn->insts.data[did], &off)) {
            pa_all_fold[v] = 1u;
        }
    }

    /* Pass A: compute LCA of all semantic uses of every value and check ptr_add foldability. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                    PirValueId uv = ins->operands[k].u.val;
                    use_lca[uv] = opt_dom_lca(&dom, use_lca[uv], b);
                    if (pa_all_fold[uv]) {
                        int64_t off = 0;
                        const PirInst *dpa = &fn->insts.data[fn->values.data[uv].def_inst];
                        if (!opt_is_small_const_ptr_add(dpa, &off) ||
                            !opt_ptr_use_is_free_fold(target, ins, k, off)) {
                            pa_all_fold[uv] = 0u;
                        }
                    }
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nv) {
                        PirValueId uv = bt->args[k].u.val;
                        use_lca[uv] = opt_dom_lca(&dom, use_lca[uv], b);
                        pa_all_fold[uv] = 0u;
                    }
                }
            }
        }
    }

    bool changed = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!cfg.reachable[b]) continue;
        PirBlock *blk = &fn->blocks.data[b];
        uint32_t out_n = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            bool is_ca = opt_is_sinkable_const_addr(mod, ins);
            bool is_pa = (!is_ca && ins->results[0] != PIR_INVALID_ID &&
                          ins->results[0] < nv && pa_all_fold[ins->results[0]] != 0u);
            if (is_ca || is_pa) {
                PirValueId rv = ins->results[0];
                PirBlockId dst = (rv < nv) ? use_lca[rv] : PIR_INVALID_ID;
                if (dst != PIR_INVALID_ID && dst != b && dst < nb && cfg.reachable[dst] &&
                    pir_dom_dominates(&dom, b, dst)) {
                    if (is_ca) {
                        while (dst != b && ldepth[dst] > ldepth[b]) {
                            PirBlockId p = dom.idom[dst];
                            if (p == dst || p == PIR_INVALID_ID) { dst = b; break; }
                            dst = p;
                        }
                        if (ldepth[dst] > ldepth[b]) dst = b;
                    }
                    if (dst != b && dst != 0u && fn->blocks.data[dst].insts.len > 0u) {
                        /* Insert at start of dst (safe: dst > 0 has no allocas; operands dominate b -> dst). */
                        PirInstIdVec *dv = &fn->blocks.data[dst].insts;
                        PIR_VEC_PUSH(dv, iid);
                        for (uint32_t m = dv->len - 1u; m > 0u; --m) {
                            dv->data[m] = dv->data[m - 1u];
                        }
                        dv->data[0] = iid;
                        fn->values.data[rv].def_block = dst;
                        changed = true;
                        continue;
                    }
                }
            }
            blk->insts.data[out_n++] = iid;
        }
        blk->insts.len = out_n;
    }

    /* Pass B: localize cross-loop const/addr into preheader and cross-loop free-disp ptr_add
     * into in-loop use LCA when its base pointer is already live inside the loop. */
    if (li.loops.len > 0u) {
        uint32_t orig_nv = fn->values.len;
        uint32_t *tot_uses = (uint32_t *)calloc(orig_nv, sizeof(uint32_t));
        uint32_t *lp_uses  = (uint32_t *)calloc(orig_nv, sizeof(uint32_t));
        uint8_t  *lp_deep  = (uint8_t *)calloc(orig_nv, sizeof(uint8_t));
        uint8_t  *lp_pa_ok = (uint8_t *)calloc(orig_nv, sizeof(uint8_t));
        PirBlockId *lp_lca = (PirBlockId *)malloc(orig_nv * sizeof(PirBlockId));
        PirValueId *vlist  = (PirValueId *)malloc(orig_nv * sizeof(PirValueId));
        if (!tot_uses || !lp_uses || !lp_deep || !lp_pa_ok || !lp_lca || !vlist) abort();
        for (uint32_t v = 0u; v < orig_nv; ++v) lp_lca[v] = PIR_INVALID_ID;

        for (uint32_t b = 0u; b < nb; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < orig_nv) {
                        tot_uses[ins->operands[k].u.val]++;
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < orig_nv) {
                            tot_uses[bt->args[k].u.val]++;
                        }
                    }
                }
            }
        }

        for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
            const PirLoop *lp = &li.loops.data[lx];
            PirBlockId hdr = lp->header;
            if (hdr == 0u || hdr >= nb || !cfg.reachable[hdr]) continue;

            /* Find unique preheader strictly dominating hdr. */
            PirBlockId pre = PIR_INVALID_ID;
            bool multi_pre = false;
            for (uint32_t pi = 0u; pi < cfg.preds[hdr].len; ++pi) {
                PirBlockId p = cfg.preds[hdr].data[pi];
                if (p < lp->num_blocks && lp->in_loop[p]) continue;
                if (pre == PIR_INVALID_ID) pre = p;
                else { multi_pre = true; break; }
            }
            if (multi_pre || pre == PIR_INVALID_ID || pre >= nb || !cfg.reachable[pre] ||
                !pir_dom_dominates(&dom, pre, hdr) || fn->blocks.data[pre].insts.len == 0u) {
                continue;
            }
            /* Only localize at loop preheaders at shallower depth than hdr (avoid hoisting into sibling). */
            if (ldepth[pre] >= ldepth[hdr]) continue;

            uint32_t vlist_len = 0u;
            for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                PirBlockId b = lp->blocks.data[bi];
                const PirBlock *blk = &fn->blocks.data[b];
                bool deeper = (ldepth[b] > ldepth[hdr]);
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
                    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < orig_nv) {
                            PirValueId uv = ins->operands[k].u.val;
                            if (lp_uses[uv] == 0u) {
                                vlist[vlist_len++] = uv;
                                lp_pa_ok[uv] = 1u;
                                lp_lca[uv]   = b;
                            } else {
                                lp_lca[uv] = opt_dom_lca(&dom, lp_lca[uv], b);
                            }
                            lp_uses[uv]++;
                            if (deeper) lp_deep[uv] = 1u;
                            if (lp_pa_ok[uv]) {
                                PirInstId udid = fn->values.data[uv].def_inst;
                                int64_t uoff = 0;
                                if (udid == PIR_INVALID_ID || udid >= fn->insts.len ||
                                    !opt_is_small_const_ptr_add(&fn->insts.data[udid], &uoff) ||
                                    !opt_ptr_use_is_free_fold(target, ins, k, uoff)) {
                                    lp_pa_ok[uv] = 0u;
                                }
                            }
                        }
                    }
                    uint32_t nt = pir_inst_target_count(ins);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                        for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                            if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < orig_nv) {
                                PirValueId uv = bt->args[k].u.val;
                                if (lp_uses[uv] == 0u) {
                                    vlist[vlist_len++] = uv;
                                    lp_lca[uv] = b;
                                } else {
                                    lp_lca[uv] = opt_dom_lca(&dom, lp_lca[uv], b);
                                }
                                lp_uses[uv]++;
                                if (deeper) lp_deep[uv] = 1u;
                                lp_pa_ok[uv] = 0u;
                            }
                        }
                    }
                }
            }

            uint32_t nloc = 0u;
            uint32_t pre_clone_ninsts = fn->insts.len;
            PirValueId loc_old[16];
            PirValueId loc_new[16];
            for (uint32_t vi = 0u; vi < vlist_len && nloc < 16u; ++vi) {
                PirValueId v = vlist[vi];
                PirBlockId db = fn->values.data[v].def_block;
                PirInstId did = fn->values.data[v].def_inst;
                if (db == PIR_INVALID_ID || did == PIR_INVALID_ID) continue;
                if (db < lp->num_blocks && lp->in_loop[db]) continue;
                if (lp_uses[v] >= tot_uses[v]) continue; /* Only used in this loop (Pass A handled). */
                const PirInst *dins = &fn->insts.data[did];
                if (lp_pa_ok[v]) {
                    PirValueId base_v = dins->operands[0].u.val;
                    PirBlockId dst_blk = lp_lca[v];
                    if (base_v < orig_nv && lp_uses[base_v] > 0u &&
                        dst_blk != PIR_INVALID_ID && dst_blk != 0u && dst_blk < nb &&
                        dst_blk < lp->num_blocks && lp->in_loop[dst_blk] &&
                        fn->blocks.data[dst_blk].insts.len > 0u &&
                        pir_dom_dominates(&dom, db, dst_blk)) {
                        PirInst clone = *dins;
                        clone.operands = pir_alloc_ops(mod, clone.operand_count);
                        memcpy(clone.operands, dins->operands, clone.operand_count * sizeof(PirOperand));
                        PirType pty = fn->values.data[v].type;
                        PirValueId nv_id = pir_fn_new_val(mod, fn, "lpa", pty, dst_blk, PIR_INVALID_ID, 0u);
                        clone.results[0] = nv_id;
                        PirInstId cid = pir_fn_append_inst(fn, NULL, clone);
                        PirInstIdVec *dv = &fn->blocks.data[dst_blk].insts;
                        PIR_VEC_PUSH(dv, cid);
                        for (uint32_t m = dv->len - 1u; m > 0u; --m) {
                            dv->data[m] = dv->data[m - 1u];
                        }
                        dv->data[0] = cid;
                        loc_old[nloc] = v;
                        loc_new[nloc] = nv_id;
                        nloc++;
                        tot_uses[v] -= lp_uses[v];
                        changed = true;
                        continue;
                    }
                }
                if (db == pre) continue;
                if (lp_uses[v] < 2u && !lp_deep[v]) continue;
                if (!opt_is_sinkable_const_addr(mod, dins)) continue;
                /* Never sink a symbol address (PIR_OP_ADDR) into a deeper loop block
                 * (e.g. an inner-loop preheader inside an outer loop). */
                if (dins->op == PIR_OP_ADDR && db < nb && ldepth[pre] > ldepth[db]) continue;
                /* Skip tiny constants (0..255) that are trivial immediates on most ISAs. */
                uint64_t cv = 0u;
                if (dins->op == PIR_OP_CONST && pir_type_is_int(dins->ty) &&
                    pir_op_const_int(fn, pir_op_val(v, dins->ty), &cv) &&
                    (cv <= 255u || (int64_t)cv >= -16)) {
                    continue;
                }
                PirInst clone = *dins;
                if (clone.operand_count > 0u) {
                    clone.operands = pir_alloc_ops(mod, clone.operand_count);
                    memcpy(clone.operands, dins->operands, clone.operand_count * sizeof(PirOperand));
                }
                PirValueId nv_id = pir_fn_new_val(mod, fn, "lca", clone.ty, pre, PIR_INVALID_ID, 0u);
                clone.results[0] = nv_id;
                PirInstId cid = pir_fn_append_inst(fn, NULL, clone);
                opt_insert_before_term(fn, pre, cid);
                loc_old[nloc] = v;
                loc_new[nloc] = nv_id;
                nloc++;
                tot_uses[v] -= lp_uses[v];
                changed = true;
            }

            if (nloc > 0u) {
                for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                    PirBlockId b = lp->blocks.data[bi];
                    const PirBlock *blk = &fn->blocks.data[b];
                    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                        /* Never rewrite newly cloned lpa/lca instructions (their operands already
                         * dominate dst_blk and rewriting could create use-before-def among clones). */
                        if (blk->insts.data[j] >= pre_clone_ninsts) continue;
                        PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                        if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
                        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                            if (ins->operands[k].kind == PIR_OPER_VAL) {
                                for (uint32_t ci = 0u; ci < nloc; ++ci) {
                                    if (ins->operands[k].u.val == loc_old[ci]) {
                                        ins->operands[k].u.val = loc_new[ci];
                                        break;
                                    }
                                }
                            }
                        }
                        uint32_t nt = pir_inst_target_count(ins);
                        for (uint32_t ti = 0u; ti < nt; ++ti) {
                            PirBranchTarget *bt = pir_inst_target(ins, ti);
                            for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                                if (bt->args[k].kind == PIR_OPER_VAL) {
                                    for (uint32_t ci = 0u; ci < nloc; ++ci) {
                                        if (bt->args[k].u.val == loc_old[ci]) {
                                            bt->args[k].u.val = loc_new[ci];
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            for (uint32_t vi = 0u; vi < vlist_len; ++vi) {
                lp_uses[vlist[vi]]  = 0u;
                lp_deep[vlist[vi]]  = 0u;
                lp_pa_ok[vlist[vi]] = 0u;
                lp_lca[vlist[vi]]   = PIR_INVALID_ID;
            }
        }

        free(vlist);
        free(lp_lca);
        free(lp_pa_ok);
        free(lp_deep);
        free(lp_uses);
        free(tot_uses);
    }

    if (changed) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    free(pa_all_fold);
    free(use_lca);
    free(ldepth);
    pir_loops_destroy(&li);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return changed;
}

/* 256-bit bitset helpers for alloca slot coloring (supports up to 256 local slots). */
enum { COLOR_SLOT_WORDS = 4u, MAX_COLOR_SLOTS = 256u };

typedef struct {
    uint64_t w[COLOR_SLOT_WORDS];
} ColorBits;

static inline bool cbits_is_zero(ColorBits a) {
    return (a.w[0] | a.w[1] | a.w[2] | a.w[3]) == 0u;
}
static inline bool cbits_test(ColorBits a, uint32_t bit) {
    return (a.w[bit >> 6u] & (UINT64_C(1) << (bit & 63u))) != 0u;
}
static inline void cbits_set(ColorBits *a, uint32_t bit) {
    a->w[bit >> 6u] |= (UINT64_C(1) << (bit & 63u));
}
static inline void cbits_clear(ColorBits *a, uint32_t bit) {
    a->w[bit >> 6u] &= ~(UINT64_C(1) << (bit & 63u));
}
static inline bool cbits_disjoint(ColorBits a, ColorBits b) {
    return ((a.w[0] & b.w[0]) | (a.w[1] & b.w[1]) |
            (a.w[2] & b.w[2]) | (a.w[3] & b.w[3])) == 0u;
}
static inline void cbits_or_eq(ColorBits *dst, ColorBits src) {
    for (uint32_t i = 0u; i < COLOR_SLOT_WORDS; ++i) dst->w[i] |= src.w[i];
}
static inline bool cbits_or_eq_chg(ColorBits *dst, ColorBits src) {
    bool chg = false;
    for (uint32_t i = 0u; i < COLOR_SLOT_WORDS; ++i) {
        uint64_t nv = dst->w[i] | src.w[i];
        if (nv != dst->w[i]) { dst->w[i] = nv; chg = true; }
    }
    return chg;
}
static inline ColorBits cbits_and(ColorBits a, ColorBits b) {
    ColorBits r;
    for (uint32_t i = 0u; i < COLOR_SLOT_WORDS; ++i) r.w[i] = a.w[i] & b.w[i];
    return r;
}
static inline ColorBits cbits_or(ColorBits a, ColorBits b) {
    ColorBits r;
    for (uint32_t i = 0u; i < COLOR_SLOT_WORDS; ++i) r.w[i] = a.w[i] | b.w[i];
    return r;
}
static inline ColorBits cbits_andnot(ColorBits a, ColorBits b) {
    ColorBits r;
    for (uint32_t i = 0u; i < COLOR_SLOT_WORDS; ++i) r.w[i] = a.w[i] & ~b.w[i];
    return r;
}

static inline uint32_t cbits_ctz64(uint64_t x) {
    uint32_t n = 0u;
    if ((x & UINT64_C(0xFFFFFFFF)) == 0u) { n += 32u; x >>= 32u; }
    if ((x & UINT64_C(0xFFFF)) == 0u)     { n += 16u; x >>= 16u; }
    if ((x & UINT64_C(0xFF)) == 0u)       { n += 8u;  x >>= 8u;  }
    if ((x & UINT64_C(0xF)) == 0u)        { n += 4u;  x >>= 4u;  }
    if ((x & UINT64_C(0x3)) == 0u)        { n += 2u;  x >>= 2u;  }
    if ((x & UINT64_C(0x1)) == 0u)        { n += 1u; }
    return n;
}

static inline uint64_t color_byte_mask(uint64_t off, uint64_t len) {
    if (len == 0u || off >= 64u) return 0u;
    if (off + len >= 64u) len = 64u - off;
    uint64_t m = (len >= 64u) ? ~UINT64_C(0) : ((UINT64_C(1) << len) - 1u);
    return m << off;
}

/* Classify an instruction's effect on candidate slot `si` (size `sz`), given
 * constant pointer offsets from the slot base:
 *   Returns 2 = full unconditional overwrite of all `sz` bytes (without reading `si`),
 *           1 = partial constant-offset overwrite of `sz <= 64` bytes (sets `*out_wmask`,
 *               without reading `si`),
 *           0 = read / unknown / read-modify-write touch (if `sz <= 64` and exact read
 *               range is known, sets `*out_rmask`, else `*out_rmask = full_mask`). */
static int color_classify_slot_touch(const PirModule *mod, const PirFunction *fn,
                                     const PirInst *ins, uint8_t ptr_bytes,
                                     const PirInstId *root_alloca,
                                     const int64_t *val_off, const bool *val_off_ok,
                                     uint32_t nvals, PirInstId slot_iid, uint64_t sz,
                                     uint64_t *out_wmask, uint64_t *out_rmask) {
    uint64_t full_m = (sz <= 64u) ? color_byte_mask(0u, sz) : ~UINT64_C(0);
    *out_wmask = 0u;
    *out_rmask = full_m;
    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) return 0;

    /* Helper: check whether operand `op` derives from `slot_iid`. */
    if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
        PirValueId pv = ins->operands[0].u.val;
        if (root_alloca[pv] == slot_iid && sz <= 64u && val_off_ok[pv] && val_off[pv] >= 0) {
            uint64_t off = (uint64_t)val_off[pv];
            uint32_t bits = pir_type_bits(ins->ty, ptr_bytes);
            uint64_t nb   = (uint64_t)((bits + 7u) / 8u);
            if (nb > 0u && off < sz && off + nb <= sz) {
                *out_rmask = color_byte_mask(off, nb);
            }
        }
        return 0;
    }

    if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u &&
        ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
        if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals &&
            root_alloca[ins->operands[0].u.val] == slot_iid) {
            return 0;
        }
        PirValueId pv = ins->operands[1].u.val;
        if (root_alloca[pv] == slot_iid && val_off_ok[pv] && val_off[pv] >= 0) {
            uint64_t off = (uint64_t)val_off[pv];
            uint32_t bits = pir_type_bits(ins->ty, ptr_bytes);
            uint64_t nb   = (uint64_t)((bits + 7u) / 8u);
            if (off == 0u && nb == sz) {
                *out_wmask = full_m;
                *out_rmask = 0u;
                return 2;
            }
            if (sz <= 64u && nb > 0u && off < sz && off + nb <= sz) {
                *out_wmask = color_byte_mask(off, nb);
                *out_rmask = 0u;
                return 1;
            }
        }
        return 0;
    }

    bool is_mem_op = false;
    bool has_src   = false;
    PirOperand dst_op = {0}, src_op = {0}, len_op = {0};
    if (ins->op == PIR_OP_MEMSET && ins->operand_count >= 3u) {
        is_mem_op = true;
        dst_op = ins->operands[0];
        len_op = ins->operands[2];
    } else if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) &&
               ins->operand_count >= 3u) {
        is_mem_op = true;
        has_src   = true;
        dst_op = ins->operands[0];
        src_op = ins->operands[1];
        len_op = ins->operands[2];
    } else if (ins->op == PIR_OP_CALL && ins->operand_count == 4u) {
        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
        if (mk == PIR_STDLIB_MEM_MEMSET) {
            is_mem_op = true;
            dst_op = ins->operands[1];
            len_op = ins->operands[3];
        } else if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
            is_mem_op = true;
            has_src   = true;
            dst_op = ins->operands[1];
            src_op = ins->operands[2];
            len_op = ins->operands[3];
        }
    }

    if (is_mem_op && dst_op.kind == PIR_OPER_VAL && dst_op.u.val < nvals) {
        bool src_same = has_src && src_op.kind == PIR_OPER_VAL &&
                        src_op.u.val < nvals && root_alloca[src_op.u.val] == slot_iid;
        if (!src_same && root_alloca[dst_op.u.val] == slot_iid) {
            uint64_t nb = 0u;
            if (pir_op_const_int(fn, len_op, &nb) && val_off_ok[dst_op.u.val] &&
                val_off[dst_op.u.val] >= 0) {
                uint64_t off = (uint64_t)val_off[dst_op.u.val];
                if (off == 0u && nb == sz) {
                    *out_wmask = full_m;
                    *out_rmask = 0u;
                    return 2;
                }
                if (sz <= 64u && nb > 0u && off < sz && off + nb <= sz) {
                    *out_wmask = color_byte_mask(off, nb);
                    *out_rmask = 0u;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Color non-escaping local alloca.ptr slots (>= 8 bytes) whose CFG lifetimes are
 * strictly disjoint. Uses exact kill-aware backward liveness (with intra-block byte
 * masks for <= 64B slots) for slots fully overwritten before every read so loop/switch-
 * local temporaries (e.g. VM case scratch structs) collapse onto a single stack slot,
 * while retaining conservative fwd_reach ∩ bwd_reach for partial-init slots.
 * Runs late in pir_opt_module after all alias-dependent passes so stack frames shrink
 * across every backend without disturbing earlier optimization passes. */
static bool pir_opt_color_alloca_slots(PirModule *mod, PirFunction *fn,
                                       const PirTargetSpec *target) {
    if (!fn || fn->blocks.len == 0u || fn->insts.len == 0u || fn->values.len == 0u) return false;
    uint8_t ptr_bytes = (target && target->ptr_bytes > 0u) ? target->ptr_bytes : 8u;
    if ((fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) return false;
    uint32_t ncand_entry = 0u;
    {
        const PirBlock *eb0 = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < eb0->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[eb0->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->imm_u64 >= 8u &&
                ins->results[0] != PIR_INVALID_ID &&
                fn->values.data[ins->results[0]].type.addrspace == 0u) {
                if (++ncand_entry >= 2u) break;
            }
        }
    }
    if (ncand_entry < 2u) return false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (pir_call_is_returns_twice(mod, &fn->insts.data[blk->insts.data[j]])) {
                return false;
            }
        }
    }

    uint32_t ninsts = fn->insts.len;
    uint32_t nvals  = fn->values.len;
    uint32_t nblks  = fn->blocks.len;

    PirInstId *root_alloca = NULL;
    bool *non_esc = find_nonescaping_allocas_ex(mod, fn, true, true, NULL, NULL, &root_alloca);
    if (!non_esc || !root_alloca) { free(non_esc); free(root_alloca); return false; }

    /* Exclude allocas referenced by dbg_declare so debug variable locations stay exact. */
    bool *has_dbg = (bool *)calloc(ninsts, sizeof(bool));
    if (!has_dbg) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_DBG_DECLARE && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                PirInstId ra = root_alloca[ins->operands[0].u.val];
                if (ra < ninsts) has_dbg[ra] = true;
            }
        }
    }

    PirInstId slots[MAX_COLOR_SLOTS];
    uint64_t  slot_sz[MAX_COLOR_SLOTS];
    uint32_t  nslots = 0u;
    int32_t  *inst_to_slot = (int32_t *)malloc(ninsts * sizeof(int32_t));
    if (!inst_to_slot) abort();
    for (uint32_t i = 0u; i < ninsts; ++i) inst_to_slot[i] = -1;

    const PirBlock *eblk = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < eblk->insts.len && nslots < MAX_COLOR_SLOTS; ++j) {
        PirInstId iid = eblk->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->imm_u64 >= 8u &&
            non_esc[iid] && !has_dbg[iid] && ins->results[0] != PIR_INVALID_ID &&
            fn->values.data[ins->results[0]].type.addrspace == 0u) {
            inst_to_slot[iid] = (int32_t)nslots;
            slots[nslots]     = iid;
            slot_sz[nslots]   = ins->imm_u64;
            nslots++;
        }
    }
    free(non_esc);
    free(has_dbg);

    if (nslots < 2u) {
        free(inst_to_slot);
        free(root_alloca);
        return false;
    }

    /* Propagate exact constant byte offsets from each candidate alloca base. */
    int64_t *val_off    = (int64_t *)calloc(nvals, sizeof(int64_t));
    bool    *val_off_ok = (bool *)calloc(nvals, sizeof(bool));
    if (!val_off || !val_off_ok) abort();
    for (uint32_t s = 0u; s < nslots; ++s) {
        PirValueId rv = fn->insts.data[slots[s]].results[0];
        if (rv < nvals) { val_off[rv] = 0; val_off_ok[rv] = true; }
    }
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        bool ochg = false;
        for (uint32_t b = 0u; b < nblks; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                PirValueId rv = ins->results[0];
                if (rv >= nvals || val_off_ok[rv]) continue;
                if ((ins->op == PIR_OP_COPY || pir_inst_is_ptr_bitcast(ins)) &&
                    ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && val_off_ok[ins->operands[0].u.val]) {
                    val_off[rv]    = val_off[ins->operands[0].u.val];
                    val_off_ok[rv] = true;
                    ochg = true;
                } else if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                           ins->operands[0].kind == PIR_OPER_VAL &&
                           ins->operands[0].u.val < nvals &&
                           val_off_ok[ins->operands[0].u.val]) {
                    int64_t delta = 0;
                    if (pir_op_const_i64(fn, ins->operands[1], &delta)) {
                        int64_t bo = val_off[ins->operands[0].u.val];
                        if (!((delta > 0 && bo > INT64_MAX - delta) ||
                              (delta < 0 && bo < INT64_MIN - delta))) {
                            val_off[rv]    = bo + delta;
                            val_off_ok[rv] = true;
                            ochg = true;
                        }
                    }
                }
            }
        }
        if (!ochg) break;
    }

    /* Record per-block touch masks, [first_touch, last_touch], and kill-aware
     * backward transfer summaries (blk_use, blk_kill). */
    uint32_t  *blk_first  = (uint32_t *)malloc((size_t)nslots * (size_t)nblks * sizeof(uint32_t));
    uint32_t  *blk_last   = (uint32_t *)malloc((size_t)nslots * (size_t)nblks * sizeof(uint32_t));
    ColorBits *touch_mask = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    ColorBits *blk_use    = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    ColorBits *blk_kill   = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    if (!blk_first || !blk_last || !touch_mask || !blk_use || !blk_kill) abort();
    for (size_t i = 0u; i < (size_t)nslots * (size_t)nblks; ++i) {
        blk_first[i] = UINT32_MAX;
        blk_last[i]  = 0u;
    }

    uint64_t req_b[MAX_COLOR_SLOTS];
    uint64_t cov_b[MAX_COLOR_SLOTS];

    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        /* First pass (forward): collect touches and [blk_first, blk_last]. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_PTR_ADD ||
                ins->op == PIR_OP_BITCAST || ins->op == PIR_OP_COPY ||
                ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
                PirInstId ra = root_alloca[ins->operands[k].u.val];
                if (ra >= ninsts) continue;
                int32_t si = inst_to_slot[ra];
                if (si < 0) continue;
                size_t idx = (size_t)si * (size_t)nblks + (size_t)b;
                if (j < blk_first[idx]) blk_first[idx] = j;
                if (j > blk_last[idx])  blk_last[idx]  = j;
                cbits_set(&touch_mask[b], (uint32_t)si);
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    PirOperand op = bt->args[ai];
                    if (op.kind != PIR_OPER_VAL || op.u.val >= nvals) continue;
                    PirInstId ra = root_alloca[op.u.val];
                    if (ra >= ninsts) continue;
                    int32_t si = inst_to_slot[ra];
                    if (si < 0) continue;
                    size_t idx = (size_t)si * (size_t)nblks + (size_t)b;
                    if (j < blk_first[idx]) blk_first[idx] = j;
                    if (j > blk_last[idx])  blk_last[idx]  = j;
                    cbits_set(&touch_mask[b], (uint32_t)si);
                }
            }
        }
        if (cbits_is_zero(touch_mask[b])) continue;

        /* Backward pass over touched slots in block `b` to compute blk_use & blk_kill. */
        for (uint32_t s = 0u; s < nslots; ++s) {
            req_b[s] = 0u;
            cov_b[s] = 0u;
        }
        for (uint32_t j = blk->insts.len; j-- > 0u; ) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_PTR_ADD ||
                ins->op == PIR_OP_BITCAST || ins->op == PIR_OP_COPY ||
                ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                continue;
            }
            ColorBits itouch = {{0u, 0u, 0u, 0u}};
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
                PirInstId ra = root_alloca[ins->operands[k].u.val];
                if (ra < ninsts && inst_to_slot[ra] >= 0) {
                    cbits_set(&itouch, (uint32_t)inst_to_slot[ra]);
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    PirOperand op = bt->args[ai];
                    if (op.kind != PIR_OPER_VAL || op.u.val >= nvals) continue;
                    PirInstId ra = root_alloca[op.u.val];
                    if (ra < ninsts && inst_to_slot[ra] >= 0) {
                        cbits_set(&itouch, (uint32_t)inst_to_slot[ra]);
                    }
                }
            }
            if (cbits_is_zero(itouch)) continue;
            for (uint32_t w = 0u; w < COLOR_SLOT_WORDS; ++w) {
                uint64_t m = itouch.w[w];
                while (m != 0u) {
                    uint32_t bit = cbits_ctz64(m);
                    m &= (m - 1u);
                    uint32_t s = (w << 6u) | bit;
                    uint64_t wm = 0u, rm = 0u;
                    int kind = color_classify_slot_touch(mod, fn, ins, ptr_bytes, root_alloca,
                                                         val_off, val_off_ok, nvals,
                                                         slots[s], slot_sz[s], &wm, &rm);
                    uint64_t full_m = (slot_sz[s] <= 64u) ? color_byte_mask(0u, slot_sz[s]) : ~UINT64_C(0);
                    if (kind == 2) {
                        req_b[s] = 0u;
                        cov_b[s] = full_m;
                        cbits_clear(&blk_use[b], s);
                        cbits_set(&blk_kill[b], s);
                    } else if (kind == 1) {
                        req_b[s] &= ~wm;
                        cov_b[s] |= wm;
                        if (req_b[s] == 0u) cbits_clear(&blk_use[b], s);
                        if (cov_b[s] == full_m) cbits_set(&blk_kill[b], s);
                    } else {
                        req_b[s] |= rm;
                        cov_b[s] &= ~rm;
                        cbits_set(&blk_use[b], s);
                        cbits_clear(&blk_kill[b], s);
                    }
                }
            }
        }
    }

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    /* 1. Kill-aware backward liveness (k_in / k_out). */
    ColorBits *k_in  = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    ColorBits *k_out = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    /* 2. Conservative fwd_out / bwd_in fallback for partial-init slots (k_in[0] set). */
    ColorBits *fwd_out = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    ColorBits *bwd_in  = (ColorBits *)calloc(nblks, sizeof(ColorBits));
    if (!k_in || !k_out || !fwd_out || !bwd_in) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        k_in[b]    = blk_use[b];
        fwd_out[b] = touch_mask[b];
        bwd_in[b]  = touch_mask[b];
    }

    bool fp_chg = true;
    while (fp_chg) {
        fp_chg = false;
        for (uint32_t ri = cfg.rpo_len; ri-- > 0u; ) {
            PirBlockId b = cfg.rpo[ri];
            ColorBits out_m = {{0u, 0u, 0u, 0u}};
            for (uint32_t si = 0u; si < cfg.succs[b].len; ++si) {
                cbits_or_eq(&out_m, k_in[cfg.succs[b].data[si]]);
            }
            k_out[b] = out_m;
            ColorBits in_m = cbits_or(blk_use[b], cbits_andnot(out_m, blk_kill[b]));
            if (cbits_or_eq_chg(&k_in[b], in_m)) fp_chg = true;
        }
    }

    /* Any slot with k_in[0] == 0 is provably fully overwritten before every read on every
     * CFG path, so kill-aware liveness is exact and preserves uninit-byte semantics. */
    ColorBits clean_mask = {{0u, 0u, 0u, 0u}};
    ColorBits dirty_mask = {{0u, 0u, 0u, 0u}};
    for (uint32_t s = 0u; s < nslots; ++s) {
        if (!cbits_test(k_in[0], s)) cbits_set(&clean_mask, s);
        else cbits_set(&dirty_mask, s);
    }

    if (!cbits_is_zero(dirty_mask)) {
        fp_chg = true;
        while (fp_chg) {
            fp_chg = false;
            for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
                PirBlockId b = cfg.rpo[ri];
                ColorBits in_m = {{0u, 0u, 0u, 0u}};
                for (uint32_t pi = 0u; pi < cfg.preds[b].len; ++pi) {
                    cbits_or_eq(&in_m, fwd_out[cfg.preds[b].data[pi]]);
                }
                if (cbits_or_eq_chg(&fwd_out[b], in_m)) fp_chg = true;
            }
        }
        fp_chg = true;
        while (fp_chg) {
            fp_chg = false;
            for (uint32_t ri = cfg.rpo_len; ri-- > 0u; ) {
                PirBlockId b = cfg.rpo[ri];
                ColorBits out_m = {{0u, 0u, 0u, 0u}};
                for (uint32_t si = 0u; si < cfg.succs[b].len; ++si) {
                    cbits_or_eq(&out_m, bwd_in[cfg.succs[b].data[si]]);
                }
                if (cbits_or_eq_chg(&bwd_in[b], out_m)) fp_chg = true;
            }
        }
    }

    /* Build exact interference graph via per-block backward walk. */
    ColorBits *interf = (ColorBits *)calloc(nslots, sizeof(ColorBits));
    if (!interf) abort();
    uint64_t live_b[MAX_COLOR_SLOTS];

    for (uint32_t b = 0u; b < nblks; ++b) {
        if (!cfg.reachable[b]) continue;
        ColorBits df_in = {{0u, 0u, 0u, 0u}};
        ColorBits df_out = {{0u, 0u, 0u, 0u}};
        if (!cbits_is_zero(dirty_mask)) {
            for (uint32_t pi = 0u; pi < cfg.preds[b].len; ++pi) {
                cbits_or_eq(&df_in, fwd_out[cfg.preds[b].data[pi]]);
            }
            df_in = cbits_and(cbits_and(df_in, bwd_in[b]), dirty_mask);
            for (uint32_t si = 0u; si < cfg.succs[b].len; ++si) {
                cbits_or_eq(&df_out, bwd_in[cfg.succs[b].data[si]]);
            }
            df_out = cbits_and(cbits_and(df_out, fwd_out[b]), dirty_mask);
        }

        ColorBits eff_in  = cbits_or(cbits_and(k_in[b], clean_mask), df_in);
        ColorBits eff_out = cbits_or(cbits_and(k_out[b], clean_mask), df_out);

        /* Record all pairs simultaneously live at block entry or block exit. */
        ColorBits boundary[2] = { eff_in, eff_out };
        for (uint32_t bi = 0u; bi < 2u; ++bi) {
            ColorBits bm = boundary[bi];
            if (cbits_is_zero(bm)) continue;
            for (uint32_t w = 0u; w < COLOR_SLOT_WORDS; ++w) {
                uint64_t m = bm.w[w];
                while (m != 0u) {
                    uint32_t bit = cbits_ctz64(m);
                    m &= (m - 1u);
                    uint32_t s = (w << 6u) | bit;
                    ColorBits others = bm;
                    cbits_clear(&others, s);
                    cbits_or_eq(&interf[s], others);
                }
            }
        }

        if (cbits_is_zero(touch_mask[b])) continue;

        /* Walk block `b` backward from eff_out to refine intra-block interference. */
        ColorBits live = eff_out;
        for (uint32_t s = 0u; s < nslots; ++s) {
            if (cbits_test(live, s)) {
                live_b[s] = (slot_sz[s] <= 64u) ? color_byte_mask(0u, slot_sz[s]) : ~UINT64_C(0);
            } else {
                live_b[s] = 0u;
            }
        }
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = blk->insts.len; j-- > 0u; ) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_PTR_ADD ||
                ins->op == PIR_OP_BITCAST || ins->op == PIR_OP_COPY ||
                ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                continue;
            }
            ColorBits itouch = {{0u, 0u, 0u, 0u}};
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
                PirInstId ra = root_alloca[ins->operands[k].u.val];
                if (ra < ninsts && inst_to_slot[ra] >= 0) {
                    cbits_set(&itouch, (uint32_t)inst_to_slot[ra]);
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    PirOperand op = bt->args[ai];
                    if (op.kind != PIR_OPER_VAL || op.u.val >= nvals) continue;
                    PirInstId ra = root_alloca[op.u.val];
                    if (ra < ninsts && inst_to_slot[ra] >= 0) {
                        cbits_set(&itouch, (uint32_t)inst_to_slot[ra]);
                    }
                }
            }
            if (cbits_is_zero(itouch)) continue;

            /* Every slot touched at instruction `j` interferes with every other live/touched slot. */
            ColorBits active_here = cbits_or(live, itouch);
            for (uint32_t w = 0u; w < COLOR_SLOT_WORDS; ++w) {
                uint64_t m = itouch.w[w];
                while (m != 0u) {
                    uint32_t bit = cbits_ctz64(m);
                    m &= (m - 1u);
                    uint32_t s = (w << 6u) | bit;
                    ColorBits others = active_here;
                    cbits_clear(&others, s);
                    cbits_or_eq(&interf[s], others);
                    for (uint32_t ow = 0u; ow < COLOR_SLOT_WORDS; ++ow) {
                        uint64_t om = others.w[ow];
                        while (om != 0u) {
                            uint32_t ob = cbits_ctz64(om);
                            om &= (om - 1u);
                            cbits_set(&interf[(ow << 6u) | ob], s);
                        }
                    }
                }
            }

            /* Update live state walking backward past instruction `j`. */
            for (uint32_t w = 0u; w < COLOR_SLOT_WORDS; ++w) {
                uint64_t m = itouch.w[w];
                while (m != 0u) {
                    uint32_t bit = cbits_ctz64(m);
                    m &= (m - 1u);
                    uint32_t s = (w << 6u) | bit;
                    if (cbits_test(clean_mask, s)) {
                        uint64_t wm = 0u, rm = 0u;
                        int kind = color_classify_slot_touch(mod, fn, ins, ptr_bytes, root_alloca,
                                                             val_off, val_off_ok, nvals,
                                                             slots[s], slot_sz[s], &wm, &rm);
                        if (kind == 2) {
                            live_b[s] = 0u;
                            cbits_clear(&live, s);
                        } else if (kind == 1) {
                            live_b[s] &= ~wm;
                            if (live_b[s] == 0u) cbits_clear(&live, s);
                        } else {
                            live_b[s] |= rm;
                            cbits_set(&live, s);
                        }
                    } else {
                        if (!cbits_test(eff_in, s) &&
                            j <= blk_first[(size_t)s * (size_t)nblks + (size_t)b]) {
                            cbits_clear(&live, s);
                        } else {
                            cbits_set(&live, s);
                        }
                    }
                }
            }
        }
    }

    /* Greedy graph coloring in descending slot-size order so large arrays share space first. */
    uint32_t order[MAX_COLOR_SLOTS];
    for (uint32_t i = 0u; i < nslots; ++i) order[i] = i;
    for (uint32_t i = 1u; i < nslots; ++i) {
        uint32_t key = order[i];
        uint64_t ksz = slot_sz[key];
        uint32_t k = i;
        while (k > 0u && slot_sz[order[k - 1u]] < ksz) {
            order[k] = order[k - 1u];
            k--;
        }
        order[k] = key;
    }

    uint32_t  color_rep[MAX_COLOR_SLOTS];
    ColorBits color_members[MAX_COLOR_SLOTS];
    uint32_t  ncolors = 0u;
    PirValueId *val_alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    bool *dead_inst = (bool *)calloc(ninsts, sizeof(bool));
    if (!val_alias || !dead_inst) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_alias[v] = PIR_INVALID_ID;

    bool changed = false;
    for (uint32_t oi = 0u; oi < nslots; ++oi) {
        uint32_t s = order[oi];
        uint32_t chosen = UINT32_MAX;
        for (uint32_t c = 0u; c < ncolors; ++c) {
            if (cbits_disjoint(color_members[c], interf[s])) {
                chosen = c;
                break;
            }
        }
        if (chosen == UINT32_MAX) {
            color_rep[ncolors] = s;
            memset(&color_members[ncolors], 0, sizeof(ColorBits));
            cbits_set(&color_members[ncolors], s);
            ncolors++;
        } else {
            cbits_set(&color_members[chosen], s);
            PirInst *rep_ins = &fn->insts.data[slots[color_rep[chosen]]];
            PirInst *cur_ins = &fn->insts.data[slots[s]];
            if (cur_ins->imm_u64 > rep_ins->imm_u64) {
                rep_ins->imm_u64 = cur_ins->imm_u64;
            }
            if (cur_ins->align > rep_ins->align) {
                rep_ins->align = cur_ins->align;
            }
            val_alias[cur_ins->results[0]] = rep_ins->results[0];
            dead_inst[slots[s]] = true;
            changed = true;
        }
    }

    if (changed) {
        pir_fn_apply_val_alias(fn, val_alias, nvals);
        PirBlock *eblk_mut = &fn->blocks.data[0];
        /* Move surviving alloca_ptr instructions to the top of entry block so any
         * merged representative dominates uses that preceded its original position. */
        PirInstId *reord = (PirInstId *)malloc(eblk_mut->insts.len * sizeof(PirInstId));
        if (!reord) abort();
        uint32_t out = 0u;
        for (uint32_t j = 0u; j < eblk_mut->insts.len; ++j) {
            PirInstId iid = eblk_mut->insts.data[j];
            if (!dead_inst[iid] && fn->insts.data[iid].op == PIR_OP_ALLOCA_PTR) {
                reord[out++] = iid;
            }
        }
        for (uint32_t j = 0u; j < eblk_mut->insts.len; ++j) {
            PirInstId iid = eblk_mut->insts.data[j];
            if (!dead_inst[iid] && fn->insts.data[iid].op != PIR_OP_ALLOCA_PTR) {
                reord[out++] = iid;
            }
        }
        memcpy(eblk_mut->insts.data, reord, out * sizeof(PirInstId));
        eblk_mut->insts.len = out;
        free(reord);
        pir_fn_sanitize_dbg_refs(fn);
    }

    free(dead_inst);
    free(val_alias);
    free(interf);
    free(fwd_out);
    free(bwd_in);
    free(k_out);
    free(k_in);
    pir_cfg_destroy(&cfg);
    free(blk_kill);
    free(blk_use);
    free(touch_mask);
    free(blk_last);
    free(blk_first);
    free(val_off_ok);
    free(val_off);
    free(inst_to_slot);
    free(root_alloca);
    return changed;
}

static bool opt_is_exc_head_addr(const PirFunction *fn, PirOperand op) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    return d->op == PIR_OP_ADDR && d->operand_count >= 1u &&
           d->operands[0].kind == PIR_OPER_SYM &&
           d->operands[0].u.sym.name != NULL &&
           strcmp(d->operands[0].u.sym.name, "__pir_exc_head") == 0;
}

static bool opt_is_alloca_based_ptr(const PirFunction *fn, PirValueId v) {
    for (int depth = 0; depth < 8; ++depth) {
        if (v >= fn->values.len) return false;
        PirInstId did = fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_ALLOCA_PTR) return true;
        if ((d->op == PIR_OP_PTR_ADD || d->op == PIR_OP_INTTOPTR ||
             d->op == PIR_OP_PTRTOINT || d->op == PIR_OP_COPY ||
             d->op == PIR_OP_BITCAST || d->op == PIR_OP_ADD || d->op == PIR_OP_AND) &&
            d->operand_count >= 1u && d->operands[0].kind == PIR_OPER_VAL) {
            v = d->operands[0].u.val;
            continue;
        }
        return false;
    }
    return false;
}

static bool opt_inst_can_unwind(const PirModule *mod, const PirInst *ins) {
    if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) return false;
        if (ins->sig_id < mod->sigs.len &&
            (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
            return false;
        }
        if (ins->operand_count > 0u && ins->operands[0].kind == PIR_OPER_SYM &&
            ins->operands[0].u.sym.id < mod->funcs.len &&
            (mod->funcs.data[ins->operands[0].u.sym.id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
            return false;
        }
        return true;
    }
    if (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT) {
        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) return false;
        if (ins->sig_id < mod->sigs.len &&
            (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
            return false;
        }
        return true;
    }
    return ins->op == PIR_OP_RESUME;
}

/* Recognize standard C/POSIX noreturn external declarations (void return, non-weak). */
static bool opt_is_std_noreturn_extern(const PirFunction *fn) {
    if (!fn || fn->is_defined || fn->linkage == PIR_LINK_WEAK || fn->is_weak_extern ||
        !fn->name || pir_fn_ret_count(fn) != 0u) {
        return false;
    }
    const char *name = pir_sym_is_raw(fn->name) ? (fn->name + 1) : fn->name;
    if (strcmp(name, "abort") == 0 ||
        strcmp(name, "exit") == 0 ||
        strcmp(name, "_exit") == 0 ||
        strcmp(name, "_Exit") == 0 ||
        strcmp(name, "quick_exit") == 0 ||
        strcmp(name, "longjmp") == 0 ||
        strcmp(name, "_longjmp") == 0 ||
        strcmp(name, "siglongjmp") == 0 ||
        strcmp(name, "__assert_fail") == 0 ||
        strcmp(name, "__assert_rtn") == 0 ||
        strcmp(name, "__stack_chk_fail") == 0 ||
        strcmp(name, "longjmperror") == 0) {
        return true;
    }
    if (fn->is_variadic && (strcmp(name, "err") == 0 || strcmp(name, "errx") == 0)) {
        return true;
    }
    if (!fn->is_variadic && fn->param_count == 3u &&
        (strcmp(name, "verr") == 0 || strcmp(name, "verrx") == 0)) {
        return true;
    }
    return false;
}

/* Early module-level interprocedural noreturn inference and attribute stamping.
 * Seeds explicit PIR_FATTR_NORETURN functions and standard C/POSIX noreturn externals,
 * then runs a monotone fixed-point over non-interposable defined functions whose
 * reachable CFG from entry has zero reachable returns or non-noreturn tailcalls.
 * Stamping PIR_FATTR_NORETURN lets simplify_cfg prune dead continuations after error
 * calls before inlining, GVN, LICM, and backend hot/cold layout. */
static bool pir_opt_infer_noreturn(PirModule *mod, const PirTargetSpec *target) {
    uint32_t nf = mod->funcs.len;
    if (nf == 0u) return false;

    uint32_t max_blks = 0u;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].blocks.len > max_blks) {
            max_blks = mod->funcs.data[fi].blocks.len;
        }
    }

    uint8_t    *is_nr = (uint8_t *)calloc(nf, 1u);
    uint8_t    *reach = (max_blks > 0u) ? (uint8_t *)malloc(max_blks) : NULL;
    PirBlockId *queue = (max_blks > 0u) ? (PirBlockId *)malloc(max_blks * sizeof(PirBlockId)) : NULL;
    if (!is_nr || (max_blks > 0u && (!reach || !queue))) {
        free(is_nr);
        free(reach);
        free(queue);
        return false;
    }

    bool fixed_export = (target != NULL &&
                         (target->os == PIR_OS_BAREMETAL ||
                          target->os == PIR_OS_MACOS ||
                          pir_os_is_win_abi(target->os)));

    for (uint32_t fi = 0u; fi < nf; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if ((fn->attrs & PIR_FATTR_NORETURN) != 0u) {
            is_nr[fi] = 1u;
        } else if (opt_is_std_noreturn_extern(fn)) {
            is_nr[fi] = 1u;
        }
    }

    if (max_blks > 0u) {
        for (uint32_t iter = 0u; iter < 32u; ++iter) {
            bool fp_changed = false;
            for (uint32_t fi = 0u; fi < nf; ++fi) {
                if (is_nr[fi]) continue;
                const PirFunction *fn = &mod->funcs.data[fi];
                if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL ||
                    (fn->attrs & PIR_FATTR_NAKED) != 0u ||
                    fn->linkage == PIR_LINK_WEAK) {
                    continue;
                }
                bool non_interposable = (fn->linkage == PIR_LINK_INTERNAL ||
                                         fn->linkage == PIR_LINK_HIDDEN ||
                                         (fixed_export && fn->linkage == PIR_LINK_EXPORT));
                if (!non_interposable) continue;

                uint32_t nb = fn->blocks.len;
                memset(reach, 0, nb);
                uint32_t qh = 0u, qt = 0u;
                reach[0] = 1u;
                queue[qt++] = 0u;

                bool can_return = false;
                while (qh < qt && !can_return) {
                    PirBlockId bid = queue[qh++];
                    const PirBlock *blk = &fn->blocks.data[bid];
                    bool block_halts = false;
                    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                        if (ins->op == PIR_OP_RET) {
                            can_return = true;
                            break;
                        }
                        if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE ||
                            ins->op == PIR_OP_RESUME) {
                            block_halts = true;
                            break;
                        }
                        if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
                            bool call_nr = false;
                            if (ins->unwind_lpad_id == 0u) {
                                if (ins->sig_id < mod->sigs.len &&
                                    (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NORETURN) != 0u) {
                                    call_nr = true;
                                } else if (ins->operand_count >= 1u &&
                                           ins->operands[0].kind == PIR_OPER_SYM &&
                                           ins->operands[0].u.sym.offset == 0) {
                                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                                    if (cid < nf && is_nr[cid]) {
                                        call_nr = true;
                                    }
                                }
                            }
                            if (call_nr) {
                                block_halts = true;
                                break;
                            }
                            if (ins->op == PIR_OP_TAILCALL) {
                                can_return = true;
                                break;
                            }
                        } else if (ins->op == PIR_OP_CALL_INDIRECT ||
                                   ins->op == PIR_OP_TAILCALL_INDIRECT) {
                            bool call_nr = (ins->unwind_lpad_id == 0u &&
                                            ins->sig_id < mod->sigs.len &&
                                            (mod->sigs.data[ins->sig_id].attrs &
                                             PIR_FATTR_NORETURN) != 0u);
                            if (call_nr) {
                                block_halts = true;
                                break;
                            }
                            if (ins->op == PIR_OP_TAILCALL_INDIRECT) {
                                can_return = true;
                                break;
                            }
                        }
                    }
                    if (can_return || block_halts || blk->insts.len == 0u) continue;
                    const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                    uint32_t nt = pir_inst_target_count(term);
                    for (uint32_t t = 0u; t < nt; ++t) {
                        PirBlockId succ = pir_inst_target_const(term, t)->target;
                        if (succ < nb && !reach[succ]) {
                            reach[succ] = 1u;
                            queue[qt++] = succ;
                        }
                    }
                }

                if (!can_return) {
                    is_nr[fi] = 1u;
                    fp_changed = true;
                }
            }
            if (!fp_changed) break;
        }
    }

    bool any_marked = false;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (is_nr[fi] && (mod->funcs.data[fi].attrs & PIR_FATTR_NORETURN) == 0u) {
            mod->funcs.data[fi].attrs |= PIR_FATTR_NORETURN;
            any_marked = true;
        }
    }

    free(is_nr);
    free(reach);
    free(queue);
    return any_marked;
}

/* Interprocedural optimistic fixed-point nounwind inference on LIR.
 * Runs after inlining and GVN/DCE so functions whose throwing paths were folded away
 * (or whose throwing callees were inlined/simplified) become nounwind, enabling callers
 * to eliminate dead __pir_setjmp frames. */
static bool pir_opt_infer_nounwind(PirModule *mod, const PirTargetSpec *target) {
    uint32_t nf = mod->funcs.len;
    if (nf == 0u) return false;

    uint32_t max_blks = 0u;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].blocks.len > max_blks) {
            max_blks = mod->funcs.data[fi].blocks.len;
        }
    }
    if (max_blks == 0u) return false;

    uint8_t    *cand_nw = (uint8_t *)calloc(nf, 1u);
    uint8_t    *reach   = (uint8_t *)malloc(max_blks);
    PirBlockId *queue   = (PirBlockId *)malloc(max_blks * sizeof(PirBlockId));
    if (!cand_nw || !reach || !queue) {
        free(cand_nw);
        free(reach);
        free(queue);
        return false;
    }

    bool bare_metal = (target != NULL && target->os == PIR_OS_BAREMETAL);
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if ((fn->attrs & PIR_FATTR_NOUNWIND) != 0u) {
            cand_nw[fi] = 1u;
            continue;
        }
        if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL) continue;
        bool non_interposable = (fn->linkage == PIR_LINK_INTERNAL ||
                                 fn->linkage == PIR_LINK_HIDDEN) ||
                                (bare_metal && fn->linkage != PIR_LINK_WEAK);
        if (non_interposable) {
            cand_nw[fi] = 1u;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t fi = 0u; fi < nf; ++fi) {
            if (!cand_nw[fi]) continue;
            const PirFunction *fn = &mod->funcs.data[fi];
            if ((fn->attrs & PIR_FATTR_NOUNWIND) != 0u) continue;
            if (!fn->is_defined || fn->blocks.len == 0u) {
                cand_nw[fi] = 0u;
                changed = true;
                continue;
            }

            uint32_t nb = fn->blocks.len;
            memset(reach, 0, nb);
            uint32_t qh = 0u, qt = 0u;
            reach[0] = 1u;
            queue[qt++] = 0u;

            bool can_throw = false;
            while (qh < qt && !can_throw) {
                PirBlockId bid = queue[qh++];
                const PirBlock *blk = &fn->blocks.data[bid];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (ins->op == PIR_OP_RESUME) {
                        can_throw = true;
                        break;
                    }
                    if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
                        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) continue;
                        bool call_nw = false;
                        if (ins->sig_id < mod->sigs.len &&
                            (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
                            call_nw = true;
                        }
                        if (!call_nw && ins->operand_count > 0u &&
                            ins->operands[0].kind == PIR_OPER_SYM &&
                            ins->operands[0].u.sym.id < nf &&
                            cand_nw[ins->operands[0].u.sym.id]) {
                            call_nw = true;
                        }
                        if (!call_nw) {
                            can_throw = true;
                            break;
                        }
                    } else if (ins->op == PIR_OP_CALL_INDIRECT ||
                               ins->op == PIR_OP_TAILCALL_INDIRECT) {
                        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) continue;
                        bool call_nw = (ins->sig_id < mod->sigs.len &&
                                        (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u);
                        if (!call_nw) {
                            can_throw = true;
                            break;
                        }
                    }
                }
                if (can_throw || blk->insts.len == 0u) continue;

                const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(term);
                for (uint32_t t = 0u; t < nt; ++t) {
                    PirBlockId succ = pir_inst_target_const(term, t)->target;
                    if (succ < nb && !reach[succ]) {
                        reach[succ] = 1u;
                        queue[qt++] = succ;
                    }
                }
            }

            if (can_throw) {
                cand_nw[fi] = 0u;
                changed = true;
            }
        }
    }

    bool any_marked = false;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (cand_nw[fi] && mod->funcs.data[fi].is_defined &&
            (mod->funcs.data[fi].attrs & PIR_FATTR_NOUNWIND) == 0u) {
            mod->funcs.data[fi].attrs |= PIR_FATTR_NOUNWIND;
            any_marked = true;
        }
    }

    free(cand_nw);
    free(reach);
    free(queue);
    return any_marked;
}

static bool opt_is_std_readonly_extern(const PirFunction *fn) {
    if (!fn || fn->is_defined || fn->is_weak_extern || fn->cc != PIR_CC_C ||
        fn->is_variadic || !fn->name || fn->cabi_ret.kind != PIR_CABI_RET_NONE ||
        (fn->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
        return false;
    }
    const char *nm = fn->name;
    return strcmp(nm, "strlen") == 0 || strcmp(nm, "strnlen") == 0 ||
           strcmp(nm, "strcmp") == 0 || strcmp(nm, "strncmp") == 0 ||
           strcmp(nm, "bcmp") == 0 || strcmp(nm, "memcmp") == 0 ||
           strcmp(nm, "memchr") == 0 || strcmp(nm, "strchr") == 0 ||
           strcmp(nm, "strrchr") == 0;
}

/* Interprocedural optimistic fixed-point readonly inference on LIR.
 * Stamps PIR_FATTR_READONLY on non-interposable defined functions whose reachable
 * CFG never writes caller-visible memory (stores and mem ops solely targeting local
 * allocas are permitted), never executes volatile/atomic/fence/varargs/exception ops,
 * and only calls readonly/pure callees. Note: pir_inst_effects keeps PIR_EFF_MAY_TRAP
 * on readonly calls so traps and non-termination remain soundly preserved. */
static bool pir_opt_infer_readonly(PirModule *mod, const PirTargetSpec *target) {
    uint32_t nf = mod->funcs.len;
    if (nf == 0u) return false;

    uint32_t max_blks = 0u;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].blocks.len > max_blks) {
            max_blks = mod->funcs.data[fi].blocks.len;
        }
    }
    if (max_blks == 0u) return false;

    uint8_t    *cand_ro = (uint8_t *)calloc(nf, 1u);
    uint8_t    *reach   = (uint8_t *)malloc(max_blks);
    PirBlockId *queue   = (PirBlockId *)malloc(max_blks * sizeof(PirBlockId));
    if (!cand_ro || !reach || !queue) {
        free(cand_ro);
        free(reach);
        free(queue);
        return false;
    }

    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool fixed_export = (target != NULL &&
                         (target->os == PIR_OS_BAREMETAL ||
                          target->os == PIR_OS_MACOS ||
                          pir_os_is_win_abi(target->os)));

    for (uint32_t fi = 0u; fi < nf; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if ((fn->attrs & PIR_FATTR_READONLY) != 0u &&
            (fn->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) == 0u &&
            fn->cabi_ret.kind == PIR_CABI_RET_NONE) {
            cand_ro[fi] = 1u;
            continue;
        }
        if (opt_is_std_readonly_extern(fn)) {
            cand_ro[fi] = 1u;
            continue;
        }
        if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL ||
            (fn->attrs & (PIR_FATTR_NAKED | PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u ||
            fn->cabi_ret.kind != PIR_CABI_RET_NONE ||
            fn->linkage == PIR_LINK_WEAK) {
            continue;
        }
        bool has_retbuf = false;
        for (uint32_t pi = 0u; pi < fn->param_count; ++pi) {
            if (fn->params[pi].abi_kind == PIR_PARAM_RETBUF) {
                has_retbuf = true;
                break;
            }
        }
        if (has_retbuf) continue;
        bool non_interposable = (fn->linkage == PIR_LINK_INTERNAL ||
                                 fn->linkage == PIR_LINK_HIDDEN ||
                                 (fixed_export && fn->linkage == PIR_LINK_EXPORT));
        if (non_interposable) {
            cand_ro[fi] = 1u;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t fi = 0u; fi < nf; ++fi) {
            if (!cand_ro[fi]) continue;
            const PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined) continue;
            if ((fn->attrs & PIR_FATTR_READONLY) != 0u) continue;
            if (fn->blocks.len == 0u) {
                cand_ro[fi] = 0u;
                changed = true;
                continue;
            }

            uint32_t nb = fn->blocks.len;
            memset(reach, 0, nb);
            uint32_t qh = 0u, qt = 0u;
            reach[0] = 1u;
            queue[qt++] = 0u;

            bool may_write = false;
            while (qh < qt && !may_write) {
                PirBlockId bid = queue[qh++];
                const PirBlock *blk = &fn->blocks.data[bid];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (pir_inst_is_dbg(ins)) continue;
                    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                        may_write = true;
                        break;
                    }
                    if (ins->op == PIR_OP_STORE) {
                        if (ins->operand_count < 2u) {
                            may_write = true;
                            break;
                        }
                        PirPtrInfo dpi = pir_alias_decompose(fn, ins->operands[1], ptr_bytes);
                        if (dpi.kind != PIR_PTR_ALLOCA || dpi.obj_id >= fn->insts.len) {
                            may_write = true;
                            break;
                        }
                        continue;
                    }
                    if (ins->op == PIR_OP_MEMSET || ins->op == PIR_OP_MEMCPY ||
                        ins->op == PIR_OP_MEMMOVE) {
                        if (ins->operand_count < 1u) {
                            may_write = true;
                            break;
                        }
                        PirPtrInfo dpi = pir_alias_decompose(fn, ins->operands[0], ptr_bytes);
                        if (dpi.kind != PIR_PTR_ALLOCA || dpi.obj_id >= fn->insts.len) {
                            may_write = true;
                            break;
                        }
                        continue;
                    }
                    if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
                        if (ins->unwind_lpad_id != 0u) {
                            may_write = true;
                            break;
                        }
                        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                        if (mk == PIR_STDLIB_MEM_MEMCMP) {
                            continue;
                        }
                        if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                            mk == PIR_STDLIB_MEM_MEMSET) {
                            PirPtrInfo dpi = pir_alias_decompose(fn, ins->operands[1], ptr_bytes);
                            if (dpi.kind == PIR_PTR_ALLOCA && dpi.obj_id < fn->insts.len) {
                                continue;
                            }
                            may_write = true;
                            break;
                        }
                        if (ins->op == PIR_OP_CALL) {
                            uint32_t ceff = pir_inst_effects(mod, fn, ins);
                            if ((ceff & PIR_EFF_PURE_HOISTABLE) != 0u ||
                                (ceff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) == 0u) {
                                continue;
                            }
                        }
                        bool call_ro = false;
                        bool sig_bad = false;
                        if (ins->sig_id < mod->sigs.len) {
                            const PirSigDef *sd = &mod->sigs.data[ins->sig_id];
                            if (sd->cabi_ret.kind != PIR_CABI_RET_NONE ||
                                (sd->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
                                sig_bad = true;
                            } else if ((sd->attrs & PIR_FATTR_READONLY) != 0u) {
                                call_ro = true;
                            }
                        }
                        if (!call_ro && !sig_bad && ins->operand_count >= 1u &&
                            ins->operands[0].kind == PIR_OPER_SYM &&
                            ins->operands[0].u.sym.is_func &&
                            ins->operands[0].u.sym.offset == 0) {
                            uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                            if (cid < nf && cand_ro[cid] &&
                                mod->funcs.data[cid].cabi_ret.kind == PIR_CABI_RET_NONE &&
                                (mod->funcs.data[cid].attrs &
                                 (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) == 0u) {
                                call_ro = true;
                            }
                        }
                        if (!call_ro) {
                            may_write = true;
                            break;
                        }
                        continue;
                    }
                    if (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                        bool call_ro = (ins->unwind_lpad_id == 0u &&
                                        ins->sig_id < mod->sigs.len &&
                                        mod->sigs.data[ins->sig_id].cabi_ret.kind == PIR_CABI_RET_NONE &&
                                        (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_READONLY) != 0u &&
                                        (mod->sigs.data[ins->sig_id].attrs &
                                         (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) == 0u);
                        if (!call_ro) {
                            may_write = true;
                            break;
                        }
                        continue;
                    }
                    if (ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
                        ins->op == PIR_OP_RESUME) {
                        may_write = true;
                        break;
                    }
                    uint32_t eff = pir_inst_effects(mod, fn, ins);
                    if ((eff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                        may_write = true;
                        break;
                    }
                }
                if (may_write || blk->insts.len == 0u) continue;

                const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(term);
                for (uint32_t t = 0u; t < nt; ++t) {
                    PirBlockId succ = pir_inst_target_const(term, t)->target;
                    if (succ < nb && !reach[succ]) {
                        reach[succ] = 1u;
                        queue[qt++] = succ;
                    }
                }
            }

            if (may_write) {
                cand_ro[fi] = 0u;
                changed = true;
            }
        }
    }

    bool any_marked = false;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (cand_ro[fi] && mod->funcs.data[fi].is_defined &&
            (mod->funcs.data[fi].attrs & PIR_FATTR_READONLY) == 0u) {
            mod->funcs.data[fi].attrs |= PIR_FATTR_READONLY;
            any_marked = true;
        }
    }

    free(cand_ro);
    free(reach);
    free(queue);
    return any_marked;
}

/* Verify along all incoming CFG paths that @__pir_exc_head holds %prev_v right before
 * instruction `stop_pos` in block `start_b` (handles both intra-block loads and loads
 * forwarded across predecessors by GVN from an earlier invoke/pop in the same function). */
static bool opt_exc_head_holds_val_at(const PirFunction *fn, const PirCfg *cfg,
                                      PirBlockId start_b, uint32_t stop_pos,
                                      PirValueId prev_v, PirInstId prev_ld_id) {
    uint32_t nb = fn->blocks.len;
    if (start_b >= nb) return false;
    /* Fast path: scan start_b backwards from stop_pos. */
    const PirBlock *sblk = &fn->blocks.data[start_b];
    for (uint32_t j = stop_pos; j > 0u; --j) {
        PirInstId iid = sblk->insts.data[j - 1u];
        if (iid == prev_ld_id) return true;
        const PirInst *mid = &fn->insts.data[iid];
        if (mid->op == PIR_OP_STORE && opt_is_exc_head_addr(fn, mid->operands[1])) {
            return (mid->operands[0].kind == PIR_OPER_VAL && mid->operands[0].u.val == prev_v);
        }
        if (mid->op == PIR_OP_CALL || mid->op == PIR_OP_CALL_INDIRECT ||
            mid->op == PIR_OP_TAILCALL || mid->op == PIR_OP_TAILCALL_INDIRECT) {
            return false;
        }
    }
    if (start_b == 0u || cfg->preds[start_b].len == 0u) return false;

    uint8_t *vis = (uint8_t *)calloc(nb, 1u);
    PirBlockId *wl = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !wl) { free(vis); free(wl); return false; }
    uint32_t qh = 0u, qt = 0u;
    for (uint32_t pi = 0u; pi < cfg->preds[start_b].len; ++pi) {
        PirBlockId p = cfg->preds[start_b].data[pi];
        if (p < nb && !vis[p]) { vis[p] = 1u; wl[qt++] = p; }
    }
    bool ok = (qt > 0u);
    uint32_t visited = 0u;
    while (qh < qt && ok) {
        if (++visited > 64u) { ok = false; break; }
        PirBlockId u = wl[qh++];
        const PirBlock *ublk = &fn->blocks.data[u];
        bool resolved = false;
        for (uint32_t j = ublk->insts.len; j > 0u; --j) {
            PirInstId iid = ublk->insts.data[j - 1u];
            if (iid == prev_ld_id) { resolved = true; break; }
            const PirInst *mid = &fn->insts.data[iid];
            if (mid->op == PIR_OP_STORE && opt_is_exc_head_addr(fn, mid->operands[1])) {
                if (mid->operands[0].kind == PIR_OPER_VAL && mid->operands[0].u.val == prev_v) {
                    resolved = true;
                } else {
                    ok = false;
                }
                break;
            }
            if (mid->op == PIR_OP_CALL || mid->op == PIR_OP_CALL_INDIRECT ||
                mid->op == PIR_OP_TAILCALL || mid->op == PIR_OP_TAILCALL_INDIRECT) {
                ok = false;
                break;
            }
        }
        if (!ok || resolved) continue;
        if (u == 0u || cfg->preds[u].len == 0u) { ok = false; break; }
        for (uint32_t pi = 0u; pi < cfg->preds[u].len; ++pi) {
            PirBlockId p = cfg->preds[u].data[pi];
            if (p < nb && !vis[p]) { vis[p] = 1u; wl[qt++] = p; }
        }
    }
    free(vis);
    free(wl);
    return ok;
}

/* Eliminate dead shadow-stack __pir_setjmp frames whose guarded region no longer
 * contains any external potentially-throwing call (e.g. after inlining + GVN range
 * analysis eliminates all throwing calls, or leaves only direct local calls to
 * @__pir_unwind_resume which can store the exception and branch directly to the
 * local catch block without executing setjmp/longjmp). */
static bool pir_opt_elim_dead_setjmp(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    PirFuncId setjmp_id = PIR_INVALID_ID;
    PirFuncId resume_id = PIR_INVALID_ID;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const char *nm = mod->funcs.data[fi].name;
        if (!nm) continue;
        if (setjmp_id == PIR_INVALID_ID && strcmp(nm, "__pir_setjmp") == 0) {
            setjmp_id = fi;
        } else if (resume_id == PIR_INVALID_ID && strcmp(nm, "__pir_unwind_resume") == 0) {
            resume_id = fi;
        }
    }
    if (setjmp_id == PIR_INVALID_ID || fn->blocks.len == 0u) return false;

    /* Quick scan: does this function even call __pir_setjmp? */
    bool has_sj = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_sj; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_SYM &&
                ins->operands[0].u.sym.id == setjmp_id) {
                has_sj = true;
                break;
            }
        }
    }
    if (!has_sj) return false;

    uint32_t nb = fn->blocks.len;
    uint8_t    *in_reg   = (uint8_t *)malloc(nb);
    PirBlockId *queue    = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    PirInstId  *pops     = (PirInstId *)malloc(nb * sizeof(PirInstId));
    PirBlockId *pop_blks = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    PirBlockId *res_blks = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    uint32_t   *res_pos  = (uint32_t *)malloc(nb * sizeof(uint32_t));
    if (!in_reg || !queue || !pops || !pop_blks || !res_blks || !res_pos) {
        free(in_reg); free(queue); free(pops); free(pop_blks); free(res_blks); free(res_pos);
        return false;
    }

    bool any_changed = false;
    bool iter_changed = true;
    while (iter_changed) {
        iter_changed = false;
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);

        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len < 3u) continue;
            PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
            const PirInst *term = &fn->insts.data[term_id];
            if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;

            PirValueId cmp_v = term->operands[0].u.val;
            PirInstId cmp_id = fn->values.data[cmp_v].def_inst;
            if (cmp_id == PIR_INVALID_ID || fn->values.data[cmp_v].def_block != b) continue;
            const PirInst *cmp = &fn->insts.data[cmp_id];
            if (cmp->op != PIR_OP_CMP_NE && cmp->op != PIR_OP_CMP_EQ) continue;

            PirValueId sj_v = PIR_INVALID_ID;
            uint64_t cz = 1u;
            if (cmp->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[1], &cz) && cz == 0u) {
                sj_v = cmp->operands[0].u.val;
            } else if (cmp->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[0], &cz) && cz == 0u) {
                sj_v = cmp->operands[1].u.val;
            }
            if (sj_v == PIR_INVALID_ID || fn->values.data[sj_v].def_block != b) continue;

            PirInstId sj_id = fn->values.data[sj_v].def_inst;
            if (sj_id == PIR_INVALID_ID) continue;
            const PirInst *sj = &fn->insts.data[sj_id];
            if (sj->op != PIR_OP_CALL || sj->operand_count < 2u ||
                sj->operands[0].kind != PIR_OPER_SYM || sj->operands[0].u.sym.id != setjmp_id) {
                continue;
            }

            /* Find sj_id position in block b. */
            uint32_t sj_pos = UINT32_MAX;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j] == sj_id) { sj_pos = j; break; }
            }
            if (sj_pos == UINT32_MAX) continue;

            /* Scan instructions in block b after sj_id (up to term_id) for any throwing
             * call, nested setjmp, or __pir_exc_head access. */
            bool after_sj_bad = false;
            for (uint32_t j = sj_pos + 1u; j + 1u < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (opt_inst_can_unwind(mod, ins) ||
                    (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                     ins->operands[0].kind == PIR_OPER_SYM &&
                     ins->operands[0].u.sym.id == setjmp_id) ||
                    (ins->op == PIR_OP_LOAD && opt_is_exc_head_addr(fn, ins->operands[0])) ||
                    (ins->op == PIR_OP_STORE && opt_is_exc_head_addr(fn, ins->operands[1]))) {
                    after_sj_bad = true;
                    break;
                }
            }
            if (after_sj_bad) continue;

            /* Find the shadow-stack push: store.ptr %exc_fr, @__pir_exc_head before sj_id in block b. */
            PirInstId push_st_id = PIR_INVALID_ID;
            PirInstId prev_st_id = PIR_INVALID_ID;
            uint32_t push_st_pos = UINT32_MAX;
            PirValueId exc_fr_v  = PIR_INVALID_ID;
            PirValueId prev_v    = PIR_INVALID_ID;
            for (uint32_t j = sj_pos; j > 0u; --j) {
                PirInstId iid = blk->insts.data[j - 1u];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                    ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                    break;
                }
                if (push_st_id == PIR_INVALID_ID && ins->op == PIR_OP_STORE &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    opt_is_exc_head_addr(fn, ins->operands[1])) {
                    push_st_id  = iid;
                    push_st_pos = j - 1u;
                    exc_fr_v    = ins->operands[0].u.val;
                } else if (push_st_id != PIR_INVALID_ID && prev_st_id == PIR_INVALID_ID &&
                           ins->op == PIR_OP_STORE &&
                           ins->operands[0].kind == PIR_OPER_VAL &&
                           ins->operands[1].kind == PIR_OPER_VAL &&
                           ins->operands[1].u.val == exc_fr_v) {
                    prev_st_id = iid;
                    prev_v     = ins->operands[0].u.val;
                    break;
                }
            }
            if (push_st_id == PIR_INVALID_ID || prev_st_id == PIR_INVALID_ID) continue;

            /* Verify prev_v came from loading @__pir_exc_head. */
            PirInstId prev_ld_id = fn->values.data[prev_v].def_inst;
            if (prev_ld_id == PIR_INVALID_ID) continue;
            const PirInst *prev_ld = &fn->insts.data[prev_ld_id];
            if (prev_ld->op != PIR_OP_LOAD || !opt_is_exc_head_addr(fn, prev_ld->operands[0])) continue;

            uint32_t catch_tidx = (cmp->op == PIR_OP_CMP_NE) ? 0u : 1u;
            PirBlockId catch_blk = term->targets[catch_tidx].target;
            PirBlockId call_blk  = term->targets[1u - catch_tidx].target;
            if (call_blk >= nb || call_blk == b) continue;

            bool clean_pops = opt_is_alloca_based_ptr(fn, exc_fr_v) &&
                              opt_exc_head_holds_val_at(fn, &cfg, b, push_st_pos, prev_v, prev_ld_id);

            /* BFS the guarded region starting at call_blk up to pop stores `store.ptr %prev_v, @__pir_exc_head`. */
            memset(in_reg, 0, nb);
            uint32_t qh = 0u, qt = 0u, npops = 0u, nres = 0u;
            in_reg[call_blk] = 1u;
            queue[qt++] = call_blk;
            bool can_throw = false;

            while (qh < qt && !can_throw) {
                PirBlockId u = queue[qh++];
                const PirBlock *ublk = &fn->blocks.data[u];
                bool hit_pop = false;
                bool hit_res = false;
                for (uint32_t j = 0u; j < ublk->insts.len; ++j) {
                    PirInstId iid = ublk->insts.data[j];
                    const PirInst *ins = &fn->insts.data[iid];
                    if (ins->op == PIR_OP_STORE &&
                        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == prev_v &&
                        opt_is_exc_head_addr(fn, ins->operands[1])) {
                        pops[npops]     = iid;
                        pop_blks[npops] = u;
                        npops++;
                        hit_pop = true;
                        /* Scan remainder of u after the pop for duplicate pops. */
                        for (uint32_t j2 = j + 1u; j2 < ublk->insts.len; ++j2) {
                            const PirInst *ins2 = &fn->insts.data[ublk->insts.data[j2]];
                            if (ins2->op == PIR_OP_STORE &&
                                ins2->operands[0].kind == PIR_OPER_VAL &&
                                ins2->operands[0].u.val == prev_v &&
                                opt_is_exc_head_addr(fn, ins2->operands[1])) {
                                clean_pops = false;
                                break;
                            }
                        }
                        break;
                    }
                    /* Direct local raise `call @__pir_unwind_resume(%exn); unreachable`
                     * inside this guarded region unwinds directly to catch_blk. */
                    if (resume_id != PIR_INVALID_ID && ins->op == PIR_OP_CALL &&
                        ins->operand_count == 2u &&
                        ins->operands[0].kind == PIR_OPER_SYM &&
                        ins->operands[0].u.sym.id == resume_id &&
                        j + 2u == ublk->insts.len &&
                        fn->insts.data[ublk->insts.data[j + 1u]].op == PIR_OP_UNREACHABLE) {
                        res_blks[nres] = u;
                        res_pos[nres]  = j;
                        nres++;
                        hit_res = true;
                        break;
                    }
                    if (opt_inst_can_unwind(mod, ins)) {
                        can_throw = true;
                        break;
                    }
                    if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                        ins->operands[0].kind == PIR_OPER_SYM &&
                        ins->operands[0].u.sym.id == setjmp_id) {
                        can_throw = true;
                        break;
                    }
                    if ((ins->op == PIR_OP_LOAD && opt_is_exc_head_addr(fn, ins->operands[0])) ||
                        (ins->op == PIR_OP_STORE && opt_is_exc_head_addr(fn, ins->operands[1]))) {
                        can_throw = true;
                        break;
                    }
                }
                if (can_throw || hit_pop || hit_res) continue;
                if (ublk->insts.len == 0u) continue;
                PirInst *uterm = &fn->insts.data[ublk->insts.data[ublk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(uterm);
                for (uint32_t t = 0u; t < nt; ++t) {
                    PirBlockId succ = pir_inst_target(uterm, t)->target;
                    if (succ == b) { can_throw = true; break; }
                    if (succ < nb && !in_reg[succ]) {
                        in_reg[succ] = 1u;
                        queue[qt++] = succ;
                    }
                }
            }
            if (can_throw) continue;

            /* Check whether all predecessors of every block in the guarded region are
             * either b (for call_blk) or inside the guarded region, and no popped block
             * branches/jumps back into the guarded region. */
            for (uint32_t qi = 0u; qi < qt && clean_pops; ++qi) {
                PirBlockId u = queue[qi];
                for (uint32_t pi = 0u; pi < cfg.preds[u].len; ++pi) {
                    PirBlockId p = cfg.preds[u].data[pi];
                    if (u == call_blk && p == b) continue;
                    if (p >= nb || !in_reg[p]) { clean_pops = false; break; }
                }
            }
            for (uint32_t pi = 0u; pi < npops && clean_pops; ++pi) {
                PirBlockId u = pop_blks[pi];
                const PirBlock *ublk = &fn->blocks.data[u];
                if (ublk->insts.len == 0u) continue;
                PirInst *uterm = &fn->insts.data[ublk->insts.data[ublk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(uterm);
                for (uint32_t t = 0u; t < nt; ++t) {
                    PirBlockId succ = pir_inst_target(uterm, t)->target;
                    if (succ < nb && in_reg[succ]) {
                        clean_pops = false;
                        break;
                    }
                }
            }

            PirInstId catch_pop_id = PIR_INVALID_ID;
            if (nres > 0u) {
                /* Local-resume collapse requires a single-predecessor catch_blk with no
                 * block params and a clean leading pop of %prev_v -> @__pir_exc_head. */
                PirBlockId ef_def = fn->values.data[exc_fr_v].def_block;
                if (!target || !clean_pops ||
                    (ef_def != 0u && ef_def != b) ||
                    catch_blk >= nb || catch_blk == b || catch_blk == call_blk ||
                    in_reg[catch_blk] ||
                    fn->blocks.data[catch_blk].params.len != 0u ||
                    term->targets[catch_tidx].arg_count != 0u ||
                    cfg.preds[catch_blk].len != 1u ||
                    cfg.preds[catch_blk].data[0] != b) {
                    continue;
                }
                const PirBlock *cblk = &fn->blocks.data[catch_blk];
                for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                    PirInstId ciid = cblk->insts.data[cj];
                    const PirInst *cins = &fn->insts.data[ciid];
                    if (cins->op == PIR_OP_STORE &&
                        cins->operands[0].kind == PIR_OPER_VAL &&
                        cins->operands[0].u.val == prev_v &&
                        opt_is_exc_head_addr(fn, cins->operands[1])) {
                        catch_pop_id = ciid;
                        break;
                    }
                    if (cins->op == PIR_OP_CALL || cins->op == PIR_OP_CALL_INDIRECT ||
                        cins->op == PIR_OP_TAILCALL || cins->op == PIR_OP_TAILCALL_INDIRECT ||
                        (cins->op == PIR_OP_LOAD && opt_is_exc_head_addr(fn, cins->operands[0])) ||
                        (cins->op == PIR_OP_STORE && opt_is_exc_head_addr(fn, cins->operands[1]))) {
                        break;
                    }
                }
                if (catch_pop_id == PIR_INVALID_ID) continue;

                /* Redirect each local `call @__pir_unwind_resume(%exn); unreachable`
                 * directly to catch_blk after storing %exn into exc_fr + pb. */
                uint32_t pb     = target->ptr_bytes;
                uint32_t ptr_al = pir_target_ptr_align(target);
                PirType tptr    = pir_type_scalar(PIR_SCALAR_PTR);
                PirType tvoid   = pir_type_scalar(PIR_SCALAR_VOID);
                PirType idx_ty  = pir_type_scalar(pir_ptr_int_scalar((uint8_t)pb));
                for (uint32_t ri = 0u; ri < nres; ++ri) {
                    PirBlockId u   = res_blks[ri];
                    uint32_t rpos  = res_pos[ri];
                    PirInst rc     = fn->insts.data[fn->blocks.data[u].insts.data[rpos]];
                    PirOperand exn = rc.operands[1];
                    exn.type       = tptr;
                    uint32_t ln    = rc.src_line;
                    uint32_t lc    = rc.loc_idx;
                    fn->blocks.data[u].insts.len = rpos;

                    PirValueId ep = pir_fn_new_val(mod, fn, "lre", tptr, u, PIR_INVALID_ID, 0u);
                    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
                    pa.operand_count = 2u;
                    pa.operands = pir_alloc_ops(mod, 2u);
                    pa.operands[0] = pir_op_val(exc_fr_v, tptr);
                    pa.operands[1] = pir_op_imm_i((uint64_t)pb, false, idx_ty);
                    pa.results[0]  = ep;
                    pir_fn_append_inst(fn, &fn->blocks.data[u].insts, pa);

                    PirInst st = pir_make_inst(PIR_OP_STORE, tptr, ln, lc);
                    st.align = ptr_al;
                    st.operand_count = 2u;
                    st.operands = pir_alloc_ops(mod, 2u);
                    st.operands[0] = exn;
                    st.operands[1] = pir_op_val(ep, tptr);
                    pir_fn_append_inst(fn, &fn->blocks.data[u].insts, st);

                    PirInst jmp = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
                    jmp.targets[0].target = catch_blk;
                    pir_fn_append_inst(fn, &fn->blocks.data[u].insts, jmp);
                }
            }

            /* Replace call @__pir_setjmp(...) with const 0. */
            PirInst *sj_mut = &fn->insts.data[sj_id];
            sj_mut->op            = PIR_OP_CONST;
            sj_mut->flags         = PIR_FLAG_NONE;
            sj_mut->sig_id        = PIR_INVALID_ID;
            sj_mut->operand_count = 1u;
            sj_mut->operands      = pir_alloc_ops(mod, 1u);
            sj_mut->operands[0]   = pir_op_imm_i(0u, false, sj_mut->ty);
            sj_mut->imm_u64       = 0u;

            if (clean_pops) {
                /* Neutralize push_st_id, prev_st_id, every pop store in R, and catch_pop_id. */
                uint32_t extra = (catch_pop_id != PIR_INVALID_ID) ? 1u : 0u;
                uint32_t del_cnt = 2u + npops + extra;
                for (uint32_t di = 0u; di < del_cnt; ++di) {
                    PirInstId did = (di == 0u) ? push_st_id
                                  : (di == 1u) ? prev_st_id
                                  : (di < 2u + npops) ? pops[di - 2u]
                                  : catch_pop_id;
                    PirInst *dm = &fn->insts.data[did];
                    dm->op            = PIR_OP_CONST;
                    dm->ty            = pir_type_scalar(PIR_SCALAR_I32);
                    dm->flags         = PIR_FLAG_NONE;
                    dm->operand_count = 0u;
                    dm->operands      = NULL;
                    dm->results[0]    = PIR_INVALID_ID;
                    dm->results[1]    = PIR_INVALID_ID;
                    dm->imm_u64       = 0u;
                }
                /* Strip neutralized stores before the next iteration. */
                for (uint32_t sb = 0u; sb < nb; ++sb) {
                    PirInstIdVec *bi = &fn->blocks.data[sb].insts;
                    uint32_t out = 0u;
                    for (uint32_t j = 0u; j < bi->len; ++j) {
                        PirInstId iid = bi->data[j];
                        const PirInst *ins = &fn->insts.data[iid];
                        if (ins->op == PIR_OP_CONST && ins->results[0] == PIR_INVALID_ID) continue;
                        bi->data[out++] = iid;
                    }
                    bi->len = out;
                }
            }
            any_changed  = true;
            iter_changed = true;
            break;
        }

        pir_cfg_destroy(&cfg);
    }

    if (any_changed) {
        pir_fn_sanitize_dbg_refs(fn);
    }

    free(res_pos);
    free(res_blks);
    free(in_reg);
    free(queue);
    free(pops);
    free(pop_blks);
    return any_changed;
}

static bool run_nounwind_and_dead_setjmp(OptPipe *pipe, bool o3) {
    for (int round = 0; round < 3; ++round) {
        bool nw_chg = pir_opt_infer_nounwind(pipe->mod, pipe->target);
        if (nw_chg) pipe_bump_all(pipe);
        bool sj_chg = false;
        if (!run_target(pipe, pir_opt_elim_dead_setjmp, &sj_chg)) return false;
        if (!nw_chg && !sj_chg) break;
        if (sj_chg) {
            if (!run_simplify_cfg(pipe, true)) return false;
            if (!run_mem2reg(pipe, o3))        return false;
            if (!run_gvn(pipe, true, o3))      return false;
            if (!run_dce(pipe))                return false;
            if (!run_simplify_cfg(pipe, true)) return false;
        }
    }
    return true;
}

static bool opt_block_on_cfg_cycle(const PirCfg *cfg, PirBlockId start,
                                   uint8_t *vis, PirBlockId *stk) {
    memset(vis, 0, cfg->num_blocks);
    uint32_t sp = 0u;
    for (uint32_t si = 0u; si < cfg->succs[start].len; ++si) {
        PirBlockId sb = cfg->succs[start].data[si];
        if (sb == start) return true;
        if (sb < cfg->num_blocks && !vis[sb]) {
            vis[sb] = 1u;
            stk[sp++] = sb;
        }
    }
    while (sp > 0u) {
        PirBlockId cur = stk[--sp];
        for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
            PirBlockId sb = cfg->succs[cur].data[si];
            if (sb == start) return true;
            if (sb < cfg->num_blocks && !vis[sb]) {
                vis[sb] = 1u;
                stk[sp++] = sb;
            }
        }
    }
    return false;
}

/* Promote non-loop constant-size `alloca_dyn` instructions to static entry `alloca.ptr`
 * within target-scaled stack caps, eliminating dynamic SP/FP overhead and unlocking
 * inlining + SROA (e.g. Ada constrained-after-IPA arrays, C VLAs, F77 automatic arrays). */
bool pir_opt_promote_const_alloca_dyn(PirModule *mod, PirFunction *fn,
                                      const PirTargetSpec *target) {
    if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL) return false;
    bool has_dyn = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_DYN) has_dyn = true;
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                 ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT) &&
                pir_call_is_returns_twice(mod, ins)) {
                return false;
            }
        }
    }
    if (!has_dyn) return false;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    uint8_t pb = target ? target->ptr_bytes : 8u;
    uint64_t max_cond   = (pb <= 2u) ? 128u  : (pb == 4u) ? 1024u : 4096u;
    uint64_t max_uncond = (pb <= 2u) ? 128u  : (pb == 4u) ? 2048u : 32768u;
    uint64_t max_total  = (pb <= 2u) ? 256u  : (pb == 4u) ? 4096u : 65536u;
    uint32_t native_al  = pir_target_max_native_alloca_align(target);

    /* Collect reachable return blocks so we know whether a block executes unconditionally. */
    PirBlockId *ret_blks = (PirBlockId *)malloc((size_t)fn->blocks.len * sizeof(PirBlockId));
    uint8_t    *vis      = (uint8_t *)malloc((size_t)cfg.num_blocks);
    PirBlockId *stk      = (PirBlockId *)malloc((size_t)cfg.num_blocks * sizeof(PirBlockId));
    if (!ret_blks || !vis || !stk) abort();
    uint32_t n_rets = 0u;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_RET) {
            ret_blks[n_rets++] = b;
        }
    }

    uint32_t entry_ins_pos = 0u;
    {
        const PirBlock *eb = &fn->blocks.data[0];
        while (entry_ins_pos + 1u < eb->insts.len &&
               fn->insts.data[eb->insts.data[entry_ins_pos]].op == PIR_OP_ALLOCA_PTR) {
            entry_ins_pos++;
        }
    }

    uint64_t promoted_total = 0u;
    bool changed = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg.reachable[b]) continue;
        bool blk_checked_cycle = false;
        bool blk_in_cycle      = false;
        bool blk_uncond        = (b == 0u);
        if (b != 0u && n_rets > 0u) {
            blk_uncond = true;
            for (uint32_t ri = 0u; ri < n_rets; ++ri) {
                if (!pir_dom_dominates(&dom, b, ret_blks[ri])) {
                    blk_uncond = false;
                    break;
                }
            }
        }
        uint64_t limit = blk_uncond ? max_uncond : max_cond;

        PirBlock *blk = &fn->blocks.data[b];
        uint32_t j = 0u;
        while (j < blk->insts.len) {
            PirInstId iid = blk->insts.data[j];
            PirInst *ins = &fn->insts.data[iid];
            if (ins->op != PIR_OP_ALLOCA_DYN || ins->operand_count != 1u ||
                ins->results[0] == PIR_INVALID_ID || ins->results[0] >= fn->values.len) {
                j++;
                continue;
            }
            if (ins->align > native_al) {
                j++;
                continue;
            }
            uint64_t raw_sz = 0u;
            if (!pir_op_const_int(fn, ins->operands[0], &raw_sz)) {
                j++;
                continue;
            }
            uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
            if (sbits == 0u || sbits > 64u) {
                j++;
                continue;
            }
            uint64_t sz = raw_sz & pir_mask_bits(sbits);
            if (sz < 1u || sz > limit || promoted_total > max_total - sz) {
                j++;
                continue;
            }
            if (!blk_checked_cycle) {
                blk_in_cycle      = (b != 0u) && opt_block_on_cfg_cycle(&cfg, b, vis, stk);
                blk_checked_cycle = true;
            }
            if (blk_in_cycle) {
                break;
            }

            ins->op            = PIR_OP_ALLOCA_PTR;
            ins->operand_count = 0u;
            ins->operands      = NULL;
            ins->imm_u64       = sz;
            ins->flags         = 0u;
            promoted_total    += sz;
            changed            = true;

            if (b != 0u) {
                for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                    blk->insts.data[k - 1u] = blk->insts.data[k];
                }
                blk->insts.len--;

                PirBlock *eb = &fn->blocks.data[0];
                PIR_VEC_PUSH(&eb->insts, iid);
                for (uint32_t k = eb->insts.len - 1u; k > entry_ins_pos; --k) {
                    eb->insts.data[k] = eb->insts.data[k - 1u];
                }
                eb->insts.data[entry_ins_pos++] = iid;
                fn->values.data[ins->results[0]].def_block = 0u;
                /* Re-fetch blk pointer (fn->blocks did not resize, only eb->insts did). */
                continue;
            }
            j++;
        }
    }

    free(stk);
    free(vis);
    free(ret_blks);

    /* If no alloca_dyn remains in any reachable block, clean up dead stacksave/stackrestore pairs
     * so inlining is unlocked (e.g. C VLAs whose size folded to a constant). */
    if (changed) {
        bool any_dyn_left = false;
        for (uint32_t b = 0u; b < fn->blocks.len && !any_dyn_left; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (fn->insts.data[blk->insts.data[j]].op == PIR_OP_ALLOCA_DYN) {
                    any_dyn_left = true;
                    break;
                }
            }
        }
        if (!any_dyn_left) {
            uint32_t nvals = fn->values.len;
            uint32_t *uses = pir_fn_build_use_counts(fn);
            uint32_t *ruses = (uint32_t *)calloc((size_t)nvals, sizeof(uint32_t));
            bool     *is_ss = (bool *)calloc((size_t)nvals, sizeof(bool));
            if (!ruses || !is_ss) abort();
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                if (!cfg.reachable[b]) continue;
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (ins->op == PIR_OP_STACKSAVE &&
                        ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals) {
                        is_ss[ins->results[0]] = true;
                    } else if (ins->op == PIR_OP_STACKRESTORE && ins->operand_count == 1u &&
                               ins->operands[0].kind == PIR_OPER_VAL &&
                               ins->operands[0].u.val < nvals) {
                        ruses[ins->operands[0].u.val]++;
                    }
                }
            }
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                if (!cfg.reachable[b]) continue;
                PirBlock *blk = &fn->blocks.data[b];
                uint32_t out = 0u;
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    PirInstId iid = blk->insts.data[j];
                    const PirInst *ins = &fn->insts.data[iid];
                    if (ins->op == PIR_OP_STACKRESTORE && ins->operand_count == 1u &&
                        ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        is_ss[ins->operands[0].u.val] &&
                        ruses[ins->operands[0].u.val] == uses[ins->operands[0].u.val]) {
                        continue;
                    }
                    if (ins->op == PIR_OP_STACKSAVE &&
                        ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                        ruses[ins->results[0]] == uses[ins->results[0]]) {
                        continue;
                    }
                    blk->insts.data[out++] = iid;
                }
                blk->insts.len = out;
            }
            free(is_ss);
            free(ruses);
            free(uses);
        }
    }

    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return changed;
}

typedef struct {
    const PirTargetSpec *target;
    PirInstId           *init_call;
    PirBlockId          *init_blk;
    uint32_t            *init_pos;
    PirOperand          *init_sym;
    uint32_t            *init_gid;
    uint32_t            *init_need_align;
} OptRoAllocaCtx;

static bool opt_ro_alloca_filter(const PirModule *mod, const PirFunction *fn,
                                 PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                 const PirInst *ins, const PirInstId *root_alloca,
                                 const uint32_t *use_count, bool *non_esc, void *user) {
    OptRoAllocaCtx *rctx = (OptRoAllocaCtx *)user;
    uint32_t nvals = fn->values.len;
    PirOperand dst_op, src_op, len_op;
    if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) &&
        (ins->flags & PIR_FLAG_VOLATILE) == 0u && ins->operand_count == 3u) {
        dst_op = ins->operands[0];
        src_op = ins->operands[1];
        len_op = ins->operands[2];
    } else {
        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
        bool ret_unused = (ins->results[0] == PIR_INVALID_ID ||
                           (ins->results[0] < nvals && use_count[ins->results[0]] == 0u));
        if ((mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE) || !ret_unused ||
            ins->unwind_lpad_id != 0u || ins->operand_count != 4u) {
            return false;
        }
        dst_op = ins->operands[1];
        src_op = ins->operands[2];
        len_op = ins->operands[3];
    }
    if (dst_op.kind != PIR_OPER_VAL || dst_op.u.val >= nvals) return false;
    PirInstId dst_a = root_alloca[dst_op.u.val];
    if (dst_a == PIR_INVALID_ID || fn->insts.data[dst_a].results[0] != dst_op.u.val ||
        fn->values.data[dst_op.u.val].type.addrspace != 0u) {
        return false;
    }
    uint64_t cpy_len = 0u;
    PirOperand len_imm;
    bool has_len = pir_op_const_int_op(fn, len_op, &len_imm) &&
                   !len_imm.u.imm_int.is_negative &&
                   len_imm.u.imm_int.hi == 0u;
    if (has_len) cpy_len = len_imm.u.imm_int.lo;
    for (int depth = 0; depth < 4 && src_op.kind == PIR_OPER_VAL && src_op.u.val < nvals; ++depth) {
        PirInstId sdid = fn->values.data[src_op.u.val].def_inst;
        if (sdid == PIR_INVALID_ID) break;
        const PirInst *sd = &fn->insts.data[sdid];
        if ((sd->op == PIR_OP_ADDR || sd->op == PIR_OP_COPY) && sd->operand_count == 1u) {
            src_op = sd->operands[0];
            continue;
        }
        break;
    }
    if (src_op.kind != PIR_OPER_SYM || src_op.u.sym.is_func || src_op.u.sym.offset != 0) {
        return false;
    }
    uint32_t gid = pir_mod_find_global(mod, &src_op);
    if (gid == PIR_INVALID_ID) return false;
    const PirGlobal *g = &mod->globals.data[gid];
    uint8_t ptr_b = rctx->target ? rctx->target->ptr_bytes : 8u;
    uint64_t gsz = pir_global_byte_size(g, ptr_b);
    uint64_t asz = fn->insts.data[dst_a].imm_u64;
    uint32_t aalign = fn->insts.data[dst_a].align ? fn->insts.data[dst_a].align : 1u;
    uint32_t galign = g->align ? g->align : 1u;
    bool can_bump_align = (galign < aalign &&
                           g->linkage == PIR_LINK_INTERNAL &&
                           g->seg == PIR_GSEG_RODATA &&
                           g->section == NULL &&
                           aalign <= 64u &&
                           (aalign & (aalign - 1u)) == 0u);
    if (g->seg != PIR_GSEG_RODATA || g->addrspace != 0u ||
        g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK || g->is_weak_extern ||
        !has_len || asz == 0u || cpy_len != asz || gsz < asz ||
        (galign < aalign && !can_bump_align)) {
        return false;
    }
    if (!non_esc[dst_a] || rctx->init_call[dst_a] != PIR_INVALID_ID) {
        non_esc[dst_a] = false;
        return false;
    }
    rctx->init_call[dst_a]       = iid;
    rctx->init_blk[dst_a]        = bid;
    rctx->init_pos[dst_a]        = inst_pos;
    rctx->init_sym[dst_a]        = src_op;
    rctx->init_gid[dst_a]        = gid;
    rctx->init_need_align[dst_a] = can_bump_align ? aalign : 0u;
    return true;
}

/* Early read-only alloca promotion before mem2reg/SROA expands <= 256B memcpy into
 * scalar/vector copies: redirects read-only local array copies straight to .rodata. */
static bool pir_opt_promote_readonly_allocas(PirModule *mod, PirFunction *fn,
                                             const PirTargetSpec *target) {
    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    if (nvals == 0u || ninsts == 0u || fn->blocks.len == 0u) return false;

    bool has_alloca = false;
    bool has_mem = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !(has_alloca && has_mem); ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR) {
                has_alloca = true;
            } else if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) &&
                       (ins->flags & PIR_FLAG_VOLATILE) == 0u && ins->operand_count == 3u) {
                has_mem = true;
            } else if (ins->op == PIR_OP_CALL) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
                    has_mem = true;
                }
            }
            if (has_alloca && has_mem) break;
        }
    }
    if (!has_alloca || !has_mem) return false;

    PirInstId  *init_call       = (PirInstId *)malloc(ninsts * sizeof(PirInstId));
    PirBlockId *init_blk        = (PirBlockId *)malloc(ninsts * sizeof(PirBlockId));
    uint32_t   *init_pos        = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    PirOperand *init_sym        = (PirOperand *)calloc(ninsts, sizeof(PirOperand));
    uint32_t   *init_gid        = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    uint32_t   *init_need_align = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    if (!init_call || !init_blk || !init_pos || !init_sym || !init_gid || !init_need_align) {
        abort();
    }
    for (uint32_t i = 0u; i < ninsts; ++i) {
        init_call[i] = PIR_INVALID_ID;
        init_blk[i]  = PIR_INVALID_ID;
        init_gid[i]  = PIR_INVALID_ID;
    }

    OptRoAllocaCtx rctx;
    rctx.target          = target;
    rctx.init_call       = init_call;
    rctx.init_blk        = init_blk;
    rctx.init_pos        = init_pos;
    rctx.init_sym        = init_sym;
    rctx.init_gid        = init_gid;
    rctx.init_need_align = init_need_align;

    PirInstId *root_alloca = NULL;
    bool *non_esc = pir_fn_find_nonescaping_allocas(mod, fn, false, opt_ro_alloca_filter,
                                                    &rctx, &root_alloca);

    bool any_cand = false;
    for (uint32_t i = 0u; i < ninsts; ++i) {
        if (non_esc[i] && init_call[i] != PIR_INVALID_ID) { any_cand = true; break; }
    }
    bool promoted = false;
    if (any_cand) {
        PirCfg cfg;
        PirDom dom;
        pir_cfg_build(&cfg, fn);
        pir_dom_build(&dom, &cfg);

        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_LOAD || ins->operand_count < 1u) continue;
                PirOperand op = ins->operands[0];
                if (op.kind != PIR_OPER_VAL || op.u.val >= nvals) continue;
                PirInstId a = root_alloca[op.u.val];
                if (a == PIR_INVALID_ID || !non_esc[a] || init_call[a] == PIR_INVALID_ID) continue;
                if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                    non_esc[a] = false;
                    continue;
                }
                PirBlockId ib = init_blk[a];
                if (ib == b) {
                    if (j <= init_pos[a]) non_esc[a] = false;
                } else if (!pir_dom_dominates(&dom, ib, b)) {
                    non_esc[a] = false;
                }
            }
        }

        bool *del_inst = NULL;
        for (uint32_t i = 0u; i < ninsts; ++i) {
            if (!non_esc[i] || init_call[i] == PIR_INVALID_ID) continue;
            if (!del_inst) {
                del_inst = (bool *)calloc(ninsts, sizeof(bool));
                if (!del_inst) abort();
            }
            if (init_need_align[i] > 0u && init_gid[i] < mod->globals.len) {
                PirGlobal *mg = &mod->globals.data[init_gid[i]];
                if (mg->align < init_need_align[i]) mg->align = init_need_align[i];
            }
            PirInst *ains = &fn->insts.data[i];
            ains->op            = PIR_OP_ADDR;
            ains->ty            = pir_type_scalar(PIR_SCALAR_PTR);
            ains->flags         = PIR_FLAG_NONE;
            ains->align         = 0u;
            ains->imm_u64       = 0u;
            ains->operands      = pir_alloc_ops(mod, 1u);
            ains->operands[0]   = init_sym[i];
            ains->operand_count = 1u;
            del_inst[init_call[i]] = true;
        }
        if (del_inst) {
            promoted = true;
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                PirBlock *blk = &fn->blocks.data[b];
                uint32_t out = 0u;
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    if (!del_inst[blk->insts.data[j]]) {
                        blk->insts.data[out++] = blk->insts.data[j];
                    }
                }
                blk->insts.len = out;
            }
            free(del_inst);
            pir_fn_sanitize_dbg_refs(fn);
        }

        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
    }

    free(non_esc);
    free(root_alloca);
    free(init_call);
    free(init_blk);
    free(init_pos);
    free(init_sym);
    free(init_gid);
    free(init_need_align);
    return promoted;
}

/* Run mem2reg/SROA BEFORE generic small memcpy/memmove/memcmp expansion so
 * padding-aware field-typed SROA handles non-escaping local allocas first without
 * blind word-chunk collisions, then re-run mem2reg only on functions changed by
 * remaining small mem expansions (via per-function epoch caching). */
static bool run_mem2reg_and_small_mem(OptPipe *p, bool o3, bool pre_inline) {
    if (!run_mem2reg(p, o3)) return false;
    bool ch = false;
    if (!run_target(p, pre_inline ? pir_opt_expand_small_mem_copies_pre
                                  : pir_opt_expand_small_mem_copies, &ch)) {
        return false;
    }
    if (ch) {
        if (!run_mem2reg(p, o3)) return false;
    }
    return true;
}

/* General single-successor code sinking pass:
 * For each reachable block B ending in `br %cond, S0, S1` (S0 != S1), sink pure
 * non-trapping instructions and safe non-volatile loads (with no intervening write,
 * barrier, call, or trapping op in B) whose uses are strictly dominated by ONE
 * single-predecessor successor Sk (pred_count[Sk] == 1, Sk != B, Sk != 0).
 * Sinking into a sole-predecessor successor can never increase dynamic execution count
 * or loop depth on any path, and moves cold/tracing/error computations off hot paths. */
static bool opt_inst_sink_cold_kind(const PirModule *mod, const PirFunction *fn,
                                    const PirInst *ins, bool *is_load_out) {
    *is_load_out = false;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        pir_inst_result_count(ins) != 1u) {
        return false;
    }
    if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR ||
        ins->op == PIR_OP_ALLOCA_DYN || ins->op == PIR_OP_STACKSAVE ||
        ins->op == PIR_OP_STACKRESTORE || ins->op == PIR_OP_FIELD_PTR ||
        ins->op == PIR_OP_ELEM_PTR || ins->op == PIR_OP_DBG_DECLARE ||
        ins->op == PIR_OP_DBG_VALUE) {
        return false;
    }
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    const uint32_t bad_common = PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM |
                                PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL |
                                PIR_EFF_CONTROL_FLOW;
    if ((eff & bad_common) != 0u) return false;

    if ((eff & PIR_EFF_MAY_READ_MEM) == 0u) {
        if ((eff & PIR_EFF_PURE_HOISTABLE) != 0u) return true;
        if (ins->op == PIR_OP_SELECT && (eff & PIR_EFF_HAS_UB_FLAG) == 0u) return true;
        return false;
    }
    if (ins->op == PIR_OP_LOAD && (eff & PIR_EFF_HAS_UB_FLAG) == 0u) {
        *is_load_out = true;
        return true;
    }
    return false;
}

static void opt_prepend_sunk_rev(PirFunction *fn, PirBlockId dst_bid,
                                 const PirInstId *rev_list, uint32_t n) {
    if (n == 0u) return;
    PirInstIdVec *dv = &fn->blocks.data[dst_bid].insts;
    uint32_t old_len = dv->len;
    for (uint32_t k = 0u; k < n; ++k) {
        PIR_VEC_PUSH(dv, PIR_INVALID_ID);
    }
    for (uint32_t k = old_len; k > 0u; --k) {
        dv->data[k - 1u + n] = dv->data[k - 1u];
    }
    for (uint32_t k = 0u; k < n; ++k) {
        PirInstId iid = rev_list[n - 1u - k];
        dv->data[k] = iid;
        PirValueId rv = fn->insts.data[iid].results[0];
        if (rv < fn->values.len) {
            fn->values.data[rv].def_block = dst_bid;
        }
    }
}

static bool pir_opt_sink_cold(PirModule *mod, PirFunction *fn,
                              const PirTargetSpec *target) {
    (void)target;
    uint32_t nb = fn->blocks.len;
    uint32_t nv = fn->values.len;
    if (nb < 3u || nv == 0u) return false;

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    PirDom dom;
    pir_dom_build(&dom, &cfg);

    PirBlockId *def_blk       = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    PirBlockId *ext_lca       = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    PirBlockId *val_sink_lca  = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    PirInstId  *sink_s0       = NULL;
    PirInstId  *sink_s1       = NULL;
    uint8_t    *sunk_flag     = NULL;
    uint32_t    scratch_cap   = 0u;
    if (!def_blk || !ext_lca || !val_sink_lca) abort();

    bool any_changed = false;
    for (uint32_t round = 0u; round < 3u; ++round) {
        bool round_changed = false;
        for (uint32_t v = 0u; v < nv; ++v) {
            def_blk[v]      = PIR_INVALID_ID;
            ext_lca[v]      = PIR_INVALID_ID;
            val_sink_lca[v] = PIR_INVALID_ID;
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                PirValueId pv = blk->params.data[k];
                if (pv < nv) def_blk[pv] = b;
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < nv) def_blk[rv] = b;
                }
            }
        }

        /* Compute LCA of all non-dbg uses outside each value's defining block. */
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                        PirValueId uv = ins->operands[k].u.val;
                        if (def_blk[uv] != b) {
                            ext_lca[uv] = opt_dom_lca(&dom, ext_lca[uv], b);
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nv) {
                            PirValueId uv = bt->args[k].u.val;
                            if (def_blk[uv] != b) {
                                ext_lca[uv] = opt_dom_lca(&dom, ext_lca[uv], b);
                            }
                        }
                    }
                }
            }
        }

        /* Walk blocks in reverse RPO (bottom-up) so sinking from b into sole-pred
         * successor s0/s1 never mutates a block visited later in the same round with
         * stale def_blk[] / ext_lca[] tables. Multi-hop sinking runs on subsequent rounds. */
        for (uint32_t ri = cfg.rpo_len; ri > 0u; --ri) {
            PirBlockId b = cfg.rpo[ri - 1u];
            if (b >= nb) continue;
            PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len < 2u) continue;
            uint32_t term_pos = blk->insts.len - 1u;
            const PirInst *term = &fn->insts.data[blk->insts.data[term_pos]];
            if (term->op != PIR_OP_BR) continue;

            PirBlockId s0 = term->targets[0].target;
            PirBlockId s1 = term->targets[1].target;
            if (s0 >= nb || s1 >= nb || s0 == s1) continue;
            bool s0_ok = (s0 != 0u && s0 != b && cfg.reachable[s0] &&
                          cfg.preds[s0].len == 1u && cfg.preds[s0].data[0] == b &&
                          fn->blocks.data[s0].insts.len > 0u);
            bool s1_ok = (s1 != 0u && s1 != b && cfg.reachable[s1] &&
                          cfg.preds[s1].len == 1u && cfg.preds[s1].data[0] == b &&
                          fn->blocks.data[s1].insts.len > 0u);
            if (!s0_ok && !s1_ok) continue;

            if (term_pos > scratch_cap) {
                uint32_t ncap = (scratch_cap > 0u) ? scratch_cap : 64u;
                while (ncap < term_pos) ncap *= 2u;
                PirInstId *ns0 = (PirInstId *)realloc(sink_s0, (size_t)ncap * sizeof(PirInstId));
                PirInstId *ns1 = (PirInstId *)realloc(sink_s1, (size_t)ncap * sizeof(PirInstId));
                uint8_t   *nsf = (uint8_t *)realloc(sunk_flag, (size_t)ncap);
                if (!ns0 || !ns1 || !nsf) abort();
                sink_s0     = ns0;
                sink_s1     = ns1;
                sunk_flag   = nsf;
                scratch_cap = ncap;
            }
            memset(sunk_flag, 0, term_pos);

            for (uint32_t j = 0u; j < term_pos; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < nv) val_sink_lca[rv] = ext_lca[rv];
                }
            }

            /* Terminator uses (condition + branch-target args) pin values in block b. */
            for (uint32_t k = 0u; k < term->operand_count; ++k) {
                if (term->operands[k].kind == PIR_OPER_VAL && term->operands[k].u.val < nv) {
                    PirValueId uv = term->operands[k].u.val;
                    if (def_blk[uv] == b) {
                        val_sink_lca[uv] = opt_dom_lca(&dom, val_sink_lca[uv], b);
                    }
                }
            }
            uint32_t tnt = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < tnt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nv) {
                        PirValueId uv = bt->args[k].u.val;
                        if (def_blk[uv] == b) {
                            val_sink_lca[uv] = opt_dom_lca(&dom, val_sink_lca[uv], b);
                        }
                    }
                }
            }

            uint32_t n_s0 = 0u;
            uint32_t n_s1 = 0u;
            bool seen_barrier = false;
            for (uint32_t j = term_pos; j > 0u; --j) {
                uint32_t idx = j - 1u;
                PirInstId iid = blk->insts.data[idx];
                const PirInst *ins = &fn->insts.data[iid];
                if (pir_inst_is_dbg(ins)) continue;

                PirBlockId eff_blk = b;
                bool is_load = false;
                if (opt_inst_sink_cold_kind(mod, fn, ins, &is_load) &&
                    (!is_load || !seen_barrier)) {
                    PirValueId rv = ins->results[0];
                    PirBlockId lca = (rv < nv) ? val_sink_lca[rv] : PIR_INVALID_ID;
                    if (lca != PIR_INVALID_ID) {
                        if (s0_ok && pir_dom_dominates(&dom, s0, lca)) {
                            eff_blk = s0;
                            sink_s0[n_s0++] = iid;
                            sunk_flag[idx] = 1u;
                        } else if (s1_ok && pir_dom_dominates(&dom, s1, lca)) {
                            eff_blk = s1;
                            sink_s1[n_s1++] = iid;
                            sunk_flag[idx] = 1u;
                        }
                    }
                }
                if (eff_blk == b) {
                    uint32_t eff = pir_inst_effects(mod, fn, ins);
                    if ((eff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                                PIR_EFF_REAL_CALL | PIR_EFF_MAY_TRAP)) != 0u) {
                        seen_barrier = true;
                    }
                }
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                        PirValueId uv = ins->operands[k].u.val;
                        if (def_blk[uv] == b) {
                            val_sink_lca[uv] = opt_dom_lca(&dom, val_sink_lca[uv], eff_blk);
                        }
                    }
                }
            }

            if (n_s0 > 0u || n_s1 > 0u) {
                uint32_t out_n = 0u;
                for (uint32_t j = 0u; j < term_pos; ++j) {
                    if (!sunk_flag[j]) {
                        blk->insts.data[out_n++] = blk->insts.data[j];
                    }
                }
                blk->insts.data[out_n++] = blk->insts.data[term_pos];
                blk->insts.len = out_n;

                opt_prepend_sunk_rev(fn, s0, sink_s0, n_s0);
                opt_prepend_sunk_rev(fn, s1, sink_s1, n_s1);
                round_changed = true;
                any_changed   = true;
            }
        }

        if (!round_changed) break;
    }

    free(sunk_flag);
    free(sink_s1);
    free(sink_s0);
    free(val_sink_lca);
    free(ext_lca);
    free(def_blk);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);

    if (any_changed) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any_changed;
}

static bool opt_cfg_has_irreducible_loop(const PirCfg *cfg, const PirDom *dom) {
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId u = cfg->rpo[ri];
        uint32_t ur = cfg->rpo_num[u];
        const PirBlockIdVec *sv = &cfg->succs[u];
        for (uint32_t s = 0u; s < sv->len; ++s) {
            PirBlockId v = sv->data[s];
            if (cfg->rpo_num[v] <= ur && !pir_dom_dominates(dom, v, u)) return true;
        }
    }
    return false;
}

static uint32_t *opt_build_loop_depths(const PirCfg *cfg, const PirDom *dom) {
    uint32_t nb = cfg->num_blocks;
    uint32_t *ldepth = (uint32_t *)calloc(nb > 0u ? nb : 1u, sizeof(uint32_t));
    if (!ldepth) abort();
    PirLoopInfo li;
    pir_loops_build(&li, cfg, dom);
    for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
        const PirLoop *lp = &li.loops.data[lx];
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            if (lp->blocks.data[bi] < nb) ldepth[lp->blocks.data[bi]]++;
        }
    }
    pir_loops_destroy(&li);
    return ldepth;
}

static bool opt_op_is_const_or_imm(const PirFunction *fn, PirOperand op) {
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    return did != PIR_INVALID_ID && did < fn->insts.len &&
           fn->insts.data[did].op == PIR_OP_CONST;
}

static PirInst opt_clone_single_inst(PirModule *mod, PirFunction *fn, PirInstId did,
                                     PirValueId orig_v, PirBlockId dst_blk,
                                     const char *pfx, PirValueId *out_val) {
    PirInst clone = fn->insts.data[did];
    PirType rty   = fn->values.data[orig_v].type;
    if (clone.operand_count > 0u && clone.operands) {
        PirOperand *ops = pir_alloc_ops(mod, clone.operand_count);
        memcpy(ops, clone.operands, (size_t)clone.operand_count * sizeof(PirOperand));
        clone.operands = ops;
    }
    PirValueId nv_id = pir_fn_new_val(mod, fn, pfx, rty, dst_blk, PIR_INVALID_ID, 0u);
    clone.results[0]    = nv_id;
    clone.results[1]    = PIR_INVALID_ID;
    clone.extra_results = NULL;
    clone.result_count  = 0u;
    *out_val = nv_id;
    return clone;
}

static void opt_lca_add_ops(const PirDom *dom, const PirBlockId *def_blk,
                            PirBlockId *lca_arr, uint32_t nv, PirBlockId filter_blk,
                            bool match_def, PirBlockId use_blk,
                            const PirOperand *ops, uint32_t n) {
    for (uint32_t k = 0u; k < n; ++k) {
        if (ops[k].kind == PIR_OPER_VAL && ops[k].u.val < nv) {
            PirValueId uv = ops[k].u.val;
            if ((def_blk[uv] == filter_blk) == match_def) {
                lca_arr[uv] = opt_dom_lca(dom, lca_arr[uv], use_blk);
            }
        }
    }
}

static bool opt_inst_tightenable(const PirModule *mod, const PirFunction *fn,
                                 const PirInst *ins) {
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        pir_inst_result_count(ins) != 1u) return false;
    if (ins->op == PIR_OP_CONST || ins->op == PIR_OP_ADDR ||
        ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR ||
        ins->op == PIR_OP_ALLOCA_DYN || ins->op == PIR_OP_STACKSAVE ||
        ins->op == PIR_OP_STACKRESTORE || ins->op == PIR_OP_FIELD_PTR ||
        ins->op == PIR_OP_ELEM_PTR || pir_inst_is_dbg(ins)) return false;
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    const uint32_t bad = PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM |
                         PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL | PIR_EFF_HAS_UB_FLAG |
                         PIR_EFF_CONTROL_FLOW;
    if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u || (eff & bad) != 0u) return false;
    PirValueId first_val = PIR_INVALID_ID;
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (opt_op_is_const_or_imm(fn, ins->operands[k])) continue;
        PirValueId uv = ins->operands[k].u.val;
        if (first_val == PIR_INVALID_ID) first_val = uv;
        else if (uv != first_val) return false;
    }
    return true;
}

static bool opt_dom_path_has_cond_branch(const PirFunction *fn, const PirCfg *cfg,
                                         const PirDom *dom, PirBlockId orig,
                                         PirBlockId dst) {
    for (PirBlockId cur = dst; cur != orig && cur != PIR_INVALID_ID; ) {
        PirBlockId par = dom->idom[cur];
        if (par == cur || par == PIR_INVALID_ID) break;
        if (cfg->succs[par].len >= 2u && fn->blocks.data[par].insts.len > 0u) {
            const PirBlock *pblk = &fn->blocks.data[par];
            PirOpcode pop = fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]].op;
            if (pop == PIR_OP_BR || pop == PIR_OP_SWITCH) return true;
        }
        cur = par;
    }
    return false;
}

/* Switch-aware dominator-tree LCA sinking for pure single-input SSA instructions.
 * Moves strictly pure ops (<= 1 live SSA input) down the dominator tree to the
 * use LCA (clamped to <= orig loop depth) across BR/SWITCH arms, calls, or loop exits. */
static bool pir_opt_tighten(PirModule *mod, PirFunction *fn) {
    uint32_t nb = fn->blocks.len, nv = fn->values.len;
    if (nb < 2u || nv == 0u) return false;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);
    if (opt_cfg_has_irreducible_loop(&cfg, &dom)) {
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        return false;
    }

    uint32_t   *ldepth   = opt_build_loop_depths(&cfg, &dom);
    PirBlockId *def_blk  = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    PirBlockId *ext_lca  = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    PirBlockId *val_lca  = (PirBlockId *)malloc(nv * sizeof(PirBlockId));
    PirBlockId *move_dst = NULL;
    uint32_t    move_cap = 0u;
    if (!def_blk || !ext_lca || !val_lca) abort();

    bool any_changed = false;
    for (uint32_t round = 0u; round < 4u; ++round) {
        bool round_changed = false;
        for (uint32_t v = 0u; v < nv; ++v) {
            def_blk[v] = ext_lca[v] = val_lca[v] = PIR_INVALID_ID;
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                if (blk->params.data[k] < nv) def_blk[blk->params.data[k]] = b;
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < nv) def_blk[rv] = b;
                }
            }
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                opt_lca_add_ops(&dom, def_blk, ext_lca, nv, b, false, b,
                                ins->operands, ins->operand_count);
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    opt_lca_add_ops(&dom, def_blk, ext_lca, nv, b, false, b,
                                    bt->args, bt->arg_count);
                }
            }
        }

        for (uint32_t ri = cfg.rpo_len; ri > 0u; --ri) {
            PirBlockId orig = cfg.rpo[ri - 1u];
            if (orig >= nb) continue;
            PirBlock *blk = &fn->blocks.data[orig];
            if (blk->insts.len < 2u) continue;
            uint32_t term_pos = blk->insts.len - 1u;
            const PirInst *term = &fn->insts.data[blk->insts.data[term_pos]];

            if (term_pos > move_cap) {
                uint32_t ncap = (move_cap > 0u) ? move_cap : 64u;
                while (ncap < term_pos) ncap *= 2u;
                PirBlockId *nmd = (PirBlockId *)realloc(move_dst, (size_t)ncap * sizeof(PirBlockId));
                if (!nmd) abort();
                move_dst = nmd;
                move_cap = ncap;
            }
            for (uint32_t j = 0u; j < term_pos; ++j) {
                move_dst[j] = PIR_INVALID_ID;
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < nv) val_lca[rv] = ext_lca[rv];
                }
            }
            opt_lca_add_ops(&dom, def_blk, val_lca, nv, orig, true, orig,
                            term->operands, term->operand_count);
            uint32_t tnt = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < tnt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                opt_lca_add_ops(&dom, def_blk, val_lca, nv, orig, true, orig,
                                bt->args, bt->arg_count);
            }

            uint32_t n_moved = 0u;
            bool seen_call_after = false;
            for (uint32_t j = term_pos; j > 0u; --j) {
                uint32_t idx = j - 1u;
                const PirInst *ins = &fn->insts.data[blk->insts.data[idx]];
                if (pir_inst_is_dbg(ins)) continue;

                PirBlockId eff_blk = orig;
                if (opt_inst_tightenable(mod, fn, ins)) {
                    PirValueId rv = ins->results[0];
                    PirBlockId lca = (rv < nv) ? val_lca[rv] : PIR_INVALID_ID;
                    if (lca != PIR_INVALID_ID && lca != orig && lca < nb &&
                        cfg.reachable[lca] && pir_dom_dominates(&dom, orig, lca)) {
                        PirBlockId dst = lca;
                        while (dst != orig && ldepth[dst] > ldepth[orig]) {
                            PirBlockId par = dom.idom[dst];
                            if (par == dst || par == PIR_INVALID_ID) { dst = orig; break; }
                            dst = par;
                        }
                        if (ldepth[dst] > ldepth[orig]) dst = orig;
                        if (dst != orig && dst != 0u && dst < nb && cfg.reachable[dst] &&
                            fn->blocks.data[dst].insts.len > 0u &&
                            pir_dom_dominates(&dom, orig, dst) &&
                            (seen_call_after || ldepth[dst] < ldepth[orig] ||
                             opt_dom_path_has_cond_branch(fn, &cfg, &dom, orig, dst))) {
                            eff_blk = dst;
                            move_dst[idx] = dst;
                            n_moved++;
                        }
                    }
                }
                if (eff_blk == orig &&
                    (pir_inst_effects(mod, fn, ins) & PIR_EFF_REAL_CALL) != 0u) {
                    seen_call_after = true;
                }
                opt_lca_add_ops(&dom, def_blk, val_lca, nv, orig, true, eff_blk,
                                ins->operands, ins->operand_count);
            }

            if (n_moved > 0u) {
                /* Prepend in reverse original order so def-before-use is preserved in dst. */
                for (uint32_t j = term_pos; j > 0u; --j) {
                    uint32_t idx = j - 1u;
                    PirBlockId dst = move_dst[idx];
                    if (dst == PIR_INVALID_ID) continue;
                    PirInstId iid = blk->insts.data[idx];
                    PirInstIdVec *dv = &fn->blocks.data[dst].insts;
                    PIR_VEC_PUSH(dv, iid);
                    if (dv->len > 1u) {
                        memmove(&dv->data[1], &dv->data[0],
                                (size_t)(dv->len - 1u) * sizeof(PirInstId));
                    }
                    dv->data[0] = iid;
                    PirValueId rv = fn->insts.data[iid].results[0];
                    if (rv < nv) fn->values.data[rv].def_block = dst;
                }
                uint32_t out_n = 0u;
                for (uint32_t j = 0u; j < term_pos; ++j) {
                    if (move_dst[j] == PIR_INVALID_ID) blk->insts.data[out_n++] = blk->insts.data[j];
                }
                blk->insts.data[out_n++] = blk->insts.data[term_pos];
                blk->insts.len = out_n;
                round_changed = any_changed = true;
            }
        }
        if (!round_changed) break;
    }

    free(move_dst);
    free(val_lca);
    free(ext_lca);
    free(def_blk);
    free(ldepth);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    if (any_changed) pir_fn_sanitize_dbg_refs(fn);
    return any_changed;
}

static bool opt_is_isel_cmp_op(const PirInst *d, const PirTargetSpec *target) {
    if (d->ty.kind != PIR_TYPE_SCALAR) return false;
    if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) return true;
    if (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE) {
        if (!target || !target->caps.has_hw_fp) return false;
        return d->ty.u.scalar != PIR_SCALAR_F64 || target->caps.has_hw_f64;
    }
    return false;
}

static bool opt_range_has_call(const PirModule *mod, const PirFunction *fn,
                               PirBlockId b, uint32_t lo, uint32_t hi) {
    const PirInstIdVec *v = &fn->blocks.data[b].insts;
    if (hi > v->len) hi = v->len;
    for (uint32_t i = lo; i < hi; ++i) {
        if ((pir_inst_effects(mod, fn, &fn->insts.data[v->data[i]]) & PIR_EFF_REAL_CALL) != 0u) {
            return true;
        }
    }
    return false;
}

static bool opt_val_live_in_blk_at(const PirFunction *fn, PirBlockId b,
                                   uint32_t start_pos, PirValueId v) {
    const PirBlock *blk = &fn->blocks.data[b];
    for (uint32_t i = start_pos; i < blk->insts.len; ++i) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[i]];
        if (!pir_inst_is_dbg(ins) && pir_inst_uses_val(ins, v)) return true;
    }
    return false;
}

/* Late comparison & scaled-index shift sinking / duplication for ISel fusion.
 * Runs after final GVN and right before pir_opt_sink_const_addr so backends see
 * single-use local CMP/FCMP before BR/SELECT and local SHL before PTR_ADD->LOAD/STORE. */
static bool pir_opt_sink_dup_isel_ops(PirModule *mod, PirFunction *fn,
                                      const PirTargetSpec *target) {
    uint32_t nb = fn->blocks.len, orig_nv = fn->values.len, orig_ni = fn->insts.len;
    if (nb == 0u || orig_nv == 0u) return false;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);
    if (opt_cfg_has_irreducible_loop(&cfg, &dom)) {
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        return false;
    }

    uint32_t *ldepth     = opt_build_loop_depths(&cfg, &dom);
    uint32_t *use_counts = pir_fn_build_use_counts(fn);
    uint32_t *orig_uc    = (uint32_t *)malloc(orig_nv * sizeof(uint32_t));
    uint8_t  *feeds_mem  = (uint8_t *)calloc(orig_nv, sizeof(uint8_t));
    if (!orig_uc || !feeds_mem) abort();
    memcpy(orig_uc, use_counts, (size_t)orig_nv * sizeof(uint32_t));

    bool has_scaled_idx = target != NULL &&
        (target->arch == PIR_ARCH_ARM64 || target->arch == PIR_ARCH_X86_64 ||
         target->arch == PIR_ARCH_ARM32 || target->arch == PIR_ARCH_THUMB2);
    if (has_scaled_idx) {
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < orig_nv) {
                    feeds_mem[ins->operands[0].u.val] = 1u;
                } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u &&
                           ins->operands[1].kind == PIR_OPER_VAL &&
                           ins->operands[1].u.val < orig_nv) {
                    feeds_mem[ins->operands[1].u.val] = 1u;
                }
            }
        }
    }

    bool changed = false;
    for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
        PirBlockId b = cfg.rpo[ri];
        for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            bool is_cmp_use = ((ins->op == PIR_OP_BR && ins->operand_count >= 1u) ||
                               (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_SCALAR &&
                                ins->operand_count == 3u)) &&
                              ins->operands[0].kind == PIR_OPER_VAL;
            bool is_shl_use = !is_cmp_use && has_scaled_idx &&
                              ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                              ins->operands[1].kind == PIR_OPER_VAL &&
                              ins->results[0] < orig_nv && feeds_mem[ins->results[0]] != 0u;
            if (!is_cmp_use && !is_shl_use) continue;

            uint32_t op_idx = is_cmp_use ? 0u : 1u;
            PirValueId cand = ins->operands[op_idx].u.val;
            if (cand >= orig_nv || use_counts[cand] == 0u || orig_uc[cand] > 4u) continue;
            uint32_t uc = use_counts[cand];

            PirInstId  did = fn->values.data[cand].def_inst;
            PirBlockId db  = fn->values.data[cand].def_block;
            if (did == PIR_INVALID_ID || did >= orig_ni || db >= nb || !cfg.reachable[db]) continue;
            if (ldepth[b] > ldepth[db] || !pir_dom_dominates(&dom, db, b)) continue;

            const PirInst *d = &fn->insts.data[did];
            if (d->results[0] != cand || d->results[1] != PIR_INVALID_ID ||
                pir_inst_result_count(d) != 1u || d->operand_count != 2u) continue;
            uint32_t deff = pir_inst_effects(mod, fn, d);
            if ((deff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                (deff & (PIR_EFF_MAY_TRAP | PIR_EFF_HAS_UB_FLAG | PIR_EFF_MAY_READ_MEM |
                         PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                continue;
            }
            if (is_cmp_use) {
                if (!opt_is_isel_cmp_op(d, target)) continue;
            } else {
                uint64_t shamt = 0u;
                if (d->op != PIR_OP_SHL || d->ty.kind != PIR_TYPE_SCALAR ||
                    d->operands[0].kind != PIR_OPER_VAL ||
                    !pir_op_const_int(fn, d->operands[1], &shamt) || shamt < 1u || shamt > 3u) {
                    continue;
                }
            }

            uint32_t d_pos = UINT32_MAX;
            const PirInstIdVec *dbv = &fn->blocks.data[db].insts;
            for (uint32_t di = 0u; di < dbv->len; ++di) {
                if (dbv->data[di] == did) { d_pos = di; break; }
            }
            if (d_pos == UINT32_MAX || (db == b && (d_pos >= j || (uc == 1u && d_pos + 1u == j)))) {
                continue;
            }

            bool op0_c = opt_op_is_const_or_imm(fn, d->operands[0]);
            bool op1_c = opt_op_is_const_or_imm(fn, d->operands[1]);
            bool same_op = (!op0_c && !op1_c && d->operands[0].u.val == d->operands[1].u.val);
            uint32_t live_pos = (db == b) ? j : 0u;
            bool op0_live = !op0_c && opt_val_live_in_blk_at(fn, b, live_pos, d->operands[0].u.val);
            bool op1_live = !op1_c && opt_val_live_in_blk_at(fn, b, live_pos, d->operands[1].u.val);
            bool direct_edge = (db == b) || (cfg.preds[b].len == 1u && cfg.preds[b].data[0] == db);
            bool call_after_d = (db == b)
                                ? opt_range_has_call(mod, fn, b, d_pos + 1u, j)
                                : opt_range_has_call(mod, fn, db, d_pos + 1u, dbv->len);
            bool call_before_j = (db != b) && opt_range_has_call(mod, fn, b, 0u, j);
            bool no_call = direct_edge && !call_after_d && !call_before_j;

            if (uc == 1u) {
                if (!(op0_c || op1_c || same_op || op0_live || op1_live || no_call)) continue;
                PirInstIdVec *bv = &fn->blocks.data[b].insts;
                if (db == b) {
                    memmove(&bv->data[d_pos], &bv->data[d_pos + 1u],
                            (size_t)(j - d_pos - 1u) * sizeof(PirInstId));
                    bv->data[j - 1u] = did;
                } else {
                    PirInstIdVec *dv = &fn->blocks.data[db].insts;
                    if (d_pos + 1u < dv->len) {
                        memmove(&dv->data[d_pos], &dv->data[d_pos + 1u],
                                (size_t)(dv->len - d_pos - 1u) * sizeof(PirInstId));
                    }
                    dv->len--;
                    PIR_VEC_PUSH(bv, did);
                    if (j + 1u < bv->len) {
                        memmove(&bv->data[j + 1u], &bv->data[j],
                                (size_t)(bv->len - j - 1u) * sizeof(PirInstId));
                    }
                    bv->data[j] = did;
                    fn->values.data[cand].def_block = b;
                    j++;
                }
                changed = true;
            } else {
                bool op0_multi = !op0_c && d->operands[0].u.val < orig_nv &&
                                 use_counts[d->operands[0].u.val] > 1u;
                bool op1_multi = !op1_c && d->operands[1].u.val < orig_nv &&
                                 use_counts[d->operands[1].u.val] > 1u;
                bool ok_dup = is_shl_use
                    ? (op0_live || no_call || (op0_multi && !call_after_d))
                    : ((op0_c || op1_c || same_op)
                       ? (op0_live || op1_live || no_call || (db != b && !call_after_d))
                       : ((op0_live && op1_live) ||
                          (no_call && (op0_live || op1_live || op0_multi || op1_multi))));
                if (!ok_dup) continue;

                PirValueId nv_id = PIR_INVALID_ID;
                PirInst clone = opt_clone_single_inst(mod, fn, did, cand, b, "isd", &nv_id);
                pir_block_insert_inst_at(fn, b, j, clone);
                fn->insts.data[iid].operands[op_idx].u.val = nv_id;
                use_counts[cand]--;
                for (uint32_t oi = 0u; oi < clone.operand_count; ++oi) {
                    if (clone.operands[oi].kind == PIR_OPER_VAL &&
                        clone.operands[oi].u.val < orig_nv) {
                        use_counts[clone.operands[oi].u.val]++;
                    }
                }
                j++;
                changed = true;
            }
        }
    }

    free(feeds_mem);
    free(orig_uc);
    free(use_counts);
    free(ldepth);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    if (changed) pir_fn_sanitize_dbg_refs(fn);
    return changed;
}

/* Edge-arg constant tightening (Go phiTighten): runs immediately after edge_split_ex
 * to materialize scalar integer/float PIR_OP_CONST edge arguments directly in the
 * predecessor block before its terminator (never pulling into a deeper loop). */
static bool pir_opt_phi_tighten(PirModule *mod, PirFunction *fn) {
    uint32_t nb = fn->blocks.len, orig_nv = fn->values.len, orig_ni = fn->insts.len;
    if (nb < 2u || orig_nv == 0u || pir_fn_has_returns_twice(mod, fn)) return false;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);
    if (opt_cfg_has_irreducible_loop(&cfg, &dom)) {
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        return false;
    }
    uint32_t *ldepth = opt_build_loop_depths(&cfg, &dom);

    enum { MAX_PHI_TIGHTEN_CLONES = 8u };
    bool changed = false;
    for (uint32_t p = 0u; p < nb; ++p) {
        if (!cfg.reachable[p]) continue;
        uint32_t plen = fn->blocks.data[p].insts.len;
        if (plen == 0u || plen > 256u) continue;
        PirInstId term_id = fn->blocks.data[p].insts.data[plen - 1u];
        PirOpcode top = fn->insts.data[term_id].op;
        if (top != PIR_OP_JMP && top != PIR_OP_BR && top != PIR_OP_SWITCH) continue;

        PirValueId cloned_old[MAX_PHI_TIGHTEN_CLONES];
        PirValueId cloned_new[MAX_PHI_TIGHTEN_CLONES];
        uint32_t n_cloned = 0u;
        uint32_t nt = pir_inst_target_count(&fn->insts.data[term_id]);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            uint32_t n_args = pir_inst_target_const(&fn->insts.data[term_id], ti)->arg_count;
            for (uint32_t k = 0u; k < n_args; ++k) {
                PirOperand arg = pir_inst_target_const(&fn->insts.data[term_id], ti)->args[k];
                if (arg.kind != PIR_OPER_VAL || arg.u.val >= orig_nv) continue;
                PirValueId v = arg.u.val;

                PirValueId reuse = PIR_INVALID_ID;
                for (uint32_t ci = 0u; ci < n_cloned; ++ci) {
                    if (cloned_old[ci] == v) { reuse = cloned_new[ci]; break; }
                }
                if (reuse != PIR_INVALID_ID) {
                    pir_inst_target(&fn->insts.data[term_id], ti)->args[k].u.val = reuse;
                    changed = true;
                    continue;
                }
                if (n_cloned >= MAX_PHI_TIGHTEN_CLONES) continue;

                PirBlockId def_blk = fn->values.data[v].def_block;
                PirInstId  did     = fn->values.data[v].def_inst;
                if (def_blk == p || def_blk >= nb || did == PIR_INVALID_ID || did >= orig_ni ||
                    ldepth[p] > ldepth[def_blk]) continue;
                const PirInst *dins = &fn->insts.data[did];
                if (dins->op != PIR_OP_CONST || dins->results[0] != v ||
                    dins->results[1] != PIR_INVALID_ID || pir_inst_result_count(dins) != 1u) {
                    continue;
                }
                if (dins->ty.kind != PIR_TYPE_SCALAR ||
                    (!pir_scalar_is_int(dins->ty.u.scalar) &&
                     !pir_scalar_is_float(dins->ty.u.scalar))) continue;

                PirValueId nv_id = PIR_INVALID_ID;
                PirInst clone = opt_clone_single_inst(mod, fn, did, v, p, "pht", &nv_id);
                PirInstId cid = pir_fn_append_inst(fn, NULL, clone);
                opt_insert_before_term(fn, p, cid);
                pir_inst_target(&fn->insts.data[term_id], ti)->args[k].u.val = nv_id;
                cloned_old[n_cloned] = v;
                cloned_new[n_cloned] = nv_id;
                n_cloned++;
                changed = true;
            }
        }
    }

    free(ldepth);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return changed;
}

/* Post-inline tail-call promotion pass:
 * Promotes tail-position `call` / `call_indirect` exposed after inlining, mem2reg,
 * and simplify_cfg into native `tailcall` / `tailcall_indirect` using the exact
 * same ABI and verifier safety rules as lower.c's sibling tailcall promotion. */
static bool opt_tc_type_is_native(const PirTargetSpec *target, PirType t) {
    uint8_t max_ib = target->caps.max_int_bits > 0u ? target->caps.max_int_bits : 64u;
    switch (t.kind) {
        case PIR_TYPE_SCALAR:
            switch (t.u.scalar) {
                case PIR_SCALAR_I8:
                case PIR_SCALAR_I16:
                case PIR_SCALAR_PTR:
                    return true;
                case PIR_SCALAR_I32:
                    return max_ib >= 32u;
                case PIR_SCALAR_I64:
                    return max_ib >= 64u;
                case PIR_SCALAR_F32:
                    return target->caps.has_hw_fp;
                case PIR_SCALAR_F64:
                    return target->caps.has_hw_f64;
                case PIR_SCALAR_F16:
                case PIR_SCALAR_I128:
                case PIR_SCALAR_IPTR:
                case PIR_SCALAR_VALIST:
                case PIR_SCALAR_VOID:
                    return false;
            }
            return false;
        case PIR_TYPE_VECTOR:
            return pir_vec_bits(t.u.vec) <= target->caps.max_simd_bits;
        case PIR_TYPE_NAMED_AGG:
            return false;
    }
    return false;
}

static bool opt_tc_plan_stack_bytes(const PirTargetSpec *target,
                                    const PirType *tys, const uint32_t *aligns,
                                    uint32_t count, uint64_t *out_bytes,
                                    uint32_t *out_max_align) {
    if (target->arch != PIR_ARCH_X86_64 && target->arch != PIR_ARCH_ARM64) {
        return false;
    }
    bool is_x64    = (target->arch == PIR_ARCH_X86_64);
    bool is_win64  = is_x64 && pir_os_is_win_abi(target->os);
    bool is_darwin = (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS);
    uint32_t gp = 0u, fp = 0u;
    uint64_t st_off = is_win64 ? 32u : 0u;
    uint32_t max_al = 1u;

    for (uint32_t i = 0u; i < count; ++i) {
        PirType t = tys[i];
        bool is_fp = (t.kind == PIR_TYPE_VECTOR) ||
                     (t.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(t.u.scalar));
        uint64_t mb = (uint64_t)(pir_type_bits(t, target->ptr_bytes) / 8u);
        uint32_t sa = aligns ? aligns[i] : 0u;

        if (is_win64) {
            if (gp < 4u) {
                gp++;
                continue;
            }
            uint64_t al = (mb > 8u) ? mb : 8u;
            if ((uint64_t)sa > al) al = (uint64_t)sa;
            uint64_t sz = (mb > 8u) ? mb : 8u;
            st_off = pir_abi_align_up(st_off, (uint32_t)al) + sz;
            if ((uint32_t)al > max_al) max_al = (uint32_t)al;
        } else if (is_x64) {
            if (is_fp && fp < 8u) { fp++; continue; }
            if (!is_fp && gp < 6u) { gp++; continue; }
            uint64_t al = (mb > 8u) ? mb : 8u;
            if ((uint64_t)sa > al) al = (uint64_t)sa;
            uint64_t sz = (mb > 8u) ? mb : 8u;
            st_off = pir_abi_align_up(st_off, (uint32_t)al) + sz;
            if ((uint32_t)al > max_al) max_al = (uint32_t)al;
        } else {
            if (is_fp && fp < 8u) { fp++; continue; }
            if (!is_fp && gp < 8u) { gp++; continue; }
            uint64_t al = is_darwin ? mb : ((mb > 8u) ? mb : 8u);
            if ((uint64_t)sa > al) al = (uint64_t)sa;
            uint64_t sz = is_darwin ? mb : ((mb > 8u) ? mb : 8u);
            st_off = pir_abi_align_up(st_off, (uint32_t)al) + sz;
            if ((uint32_t)al > max_al) max_al = (uint32_t)al;
        }
    }
    *out_bytes     = st_off;
    *out_max_align = max_al;
    return true;
}

static bool opt_tc_sym_is_weak_alias(const PirModule *mod, const char *name) {
    if (!name) return false;
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const PirAlias *al = &mod->aliases.data[i];
        if (al->linkage == PIR_LINK_WEAK && al->name && strcmp(al->name, name) == 0) {
            return true;
        }
    }
    return false;
}

static bool opt_tc_is_native_eligible(const PirModule *mod, const PirTargetSpec *target,
                                      const PirFunction *fn, const PirInst *ins) {
    if (!target || !target->caps.has_tailcall || fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        return false;
    }

    const uint32_t ret_ext_mask = PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT;
    uint32_t fn_ret_ext = fn->attrs & ret_ext_mask;

    PirCallingConv callee_cc = PIR_CC_C;
    bool callee_variadic = false;
    uint32_t callee_attrs = 0u;
    PirCabiRetInfo callee_cabi_ret;
    memset(&callee_cabi_ret, 0, sizeof(callee_cabi_ret));
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;
    const PirFunction *direct_cfn = NULL;

    if (ins->op == PIR_OP_TAILCALL) {
        if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM &&
            ins->operands[0].u.sym.id < mod->funcs.len) {
            direct_cfn = &mod->funcs.data[ins->operands[0].u.sym.id];
        }
        if (ins->sig_id < mod->sigs.len) {
            const PirSigDef *csig = &mod->sigs.data[ins->sig_id];
            callee_cc          = csig->cc;
            callee_variadic    = csig->is_variadic;
            callee_attrs       = csig->attrs;
            callee_cabi_ret    = csig->cabi_ret;
            callee_params      = csig->params;
            callee_param_count = csig->param_count;
        } else {
            if (!direct_cfn) return false;
            callee_cc          = direct_cfn->cc;
            callee_variadic    = direct_cfn->is_variadic;
            callee_attrs       = direct_cfn->attrs;
            callee_cabi_ret    = direct_cfn->cabi_ret;
            callee_params      = direct_cfn->params;
            callee_param_count = direct_cfn->param_count;
        }
    } else if (ins->op == PIR_OP_TAILCALL_INDIRECT) {
        if (ins->sig_id >= mod->sigs.len) return false;
        const PirSigDef *csig = &mod->sigs.data[ins->sig_id];
        callee_cc          = csig->cc;
        callee_variadic    = csig->is_variadic;
        callee_attrs       = csig->attrs;
        callee_cabi_ret    = csig->cabi_ret;
        callee_params      = csig->params;
        callee_param_count = csig->param_count;
    } else {
        return false;
    }

    if (callee_cc != PIR_CC_INTERNAL || callee_variadic ||
        callee_cabi_ret.kind != PIR_CABI_RET_NONE) {
        return false;
    }
    if ((callee_attrs & ret_ext_mask) != fn_ret_ext) return false;
    if (direct_cfn != NULL && ins->sig_id < mod->sigs.len &&
        (direct_cfn->attrs & ret_ext_mask) != fn_ret_ext) {
        return false;
    }
    for (uint32_t p = 0u; p < callee_param_count; ++p) {
        if ((callee_params[p].attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u ||
            callee_params[p].abi_byval_size > 0u || callee_params[p].abi_force_stack) {
            return false;
        }
    }

    uint32_t fn_rc = pir_fn_ret_count(fn);
    for (uint32_t r = 0u; r < fn_rc; ++r) {
        if (!opt_tc_type_is_native(target, pir_fn_ret_type(fn, r))) return false;
    }

    uint32_t nargs = (ins->operand_count > 1u) ? (ins->operand_count - 1u) : 0u;
    PirType  *out_tys    = nargs > 0u ? (PirType *)calloc(nargs, sizeof(PirType)) : NULL;
    uint32_t *out_aligns = nargs > 0u ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    if (nargs > 0u && (!out_tys || !out_aligns)) abort();

    bool args_ok = true;
    for (uint32_t k = 0u; k < nargs; ++k) {
        const PirOperand *op = &ins->operands[1u + k];
        PirType aty = (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len)
                      ? fn->values.data[op->u.val].type
                      : op->type;
        if (op->call_byval_size > 0u || op->call_force_stack ||
            (op->call_attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u ||
            !opt_tc_type_is_native(target, aty)) {
            args_ok = false;
            break;
        }
        uint32_t eff_al = op->call_stack_align;
        if (k < callee_param_count && callee_params[k].abi_stack_align > eff_al) {
            uint64_t mb = (uint64_t)(pir_type_bits(aty, target->ptr_bytes) / 8u);
            uint32_t nat_slot_al = (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS)
                                   ? (uint32_t)mb
                                   : (uint32_t)((mb > 8u) ? mb : 8u);
            if (callee_params[k].abi_stack_align > nat_slot_al) {
                args_ok = false;
                break;
            }
            eff_al = callee_params[k].abi_stack_align;
        }
        out_tys[k]    = aty;
        out_aligns[k] = eff_al;
    }
    if (!args_ok) {
        free(out_tys);
        free(out_aligns);
        return false;
    }

    uint64_t out_stack = 0u;
    uint32_t out_max_al = 1u;
    bool plan_ok = opt_tc_plan_stack_bytes(target, out_tys, out_aligns, nargs,
                                           &out_stack, &out_max_al);
    free(out_tys);
    free(out_aligns);
    if (!plan_ok) return false;

    uint64_t base_stack = (target->arch == PIR_ARCH_X86_64 && pir_os_is_win_abi(target->os)) ? 32u : 0u;
    if (out_stack <= base_stack) {
        return true;
    }

    if (fn->is_variadic || out_max_al > 16u || fn->param_count == 0u) {
        return false;
    }
    PirType  *in_tys    = (PirType *)calloc(fn->param_count, sizeof(PirType));
    uint32_t *in_aligns = (uint32_t *)calloc(fn->param_count, sizeof(uint32_t));
    if (!in_tys || !in_aligns) abort();
    bool in_ok = true;
    for (uint32_t p = 0u; p < fn->param_count; ++p) {
        if (fn->params[p].abi_byval_size > 0u || fn->params[p].abi_force_stack ||
            !opt_tc_type_is_native(target, fn->params[p].type)) {
            in_ok = false;
            break;
        }
        in_tys[p]    = fn->params[p].type;
        in_aligns[p] = fn->params[p].abi_stack_align;
    }
    uint64_t in_stack = 0u;
    uint32_t in_max_al = 1u;
    if (in_ok) {
        in_ok = opt_tc_plan_stack_bytes(target, in_tys, in_aligns, fn->param_count,
                                        &in_stack, &in_max_al);
    }
    free(in_tys);
    free(in_aligns);
    return in_ok && out_stack <= in_stack;
}

static bool opt_tc_is_noop_forward(const PirInst *ins) {
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
        ins->operand_count != 1u || ins->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    return ins->op == PIR_OP_COPY ||
           (ins->op == PIR_OP_BITCAST && pir_type_eq(ins->ty, ins->operands[0].type));
}

static bool opt_tc_match_block(const PirFunction *fn, const PirBlock *blk,
                               uint32_t fn_rc, const uint32_t *use_counts,
                               uint32_t uc_nvals, uint32_t *out_call_pos) {
    if (blk->insts.len < 2u || fn_rc > 16u) return false;
    uint32_t term_pos = blk->insts.len - 1u;
    const PirInst *term = &fn->insts.data[blk->insts.data[term_pos]];
    PirValueId ret_vals[16];

    if (term->op == PIR_OP_RET) {
        if (term->operand_count != fn_rc) return false;
        for (uint32_t r = 0u; r < fn_rc; ++r) {
            if (term->operands[r].kind != PIR_OPER_VAL) return false;
            ret_vals[r] = term->operands[r].u.val;
        }
    } else if (term->op == PIR_OP_JMP) {
        PirBlockId dst = term->targets[0].target;
        if (dst >= fn->blocks.len) return false;
        const PirBlock *rblk = &fn->blocks.data[dst];
        if (rblk == blk || rblk->insts.len == 0u ||
            pir_block_non_dbg_count(fn, rblk) != 1u) {
            return false;
        }
        const PirInst *rterm = &fn->insts.data[rblk->insts.data[rblk->insts.len - 1u]];
        if (rterm->op != PIR_OP_RET || rterm->operand_count != fn_rc) return false;
        if (fn_rc == 0u) {
            if (rblk->params.len != 0u || term->targets[0].arg_count != 0u) return false;
        } else {
            for (uint32_t r = 0u; r < fn_rc; ++r) {
                if (rterm->operands[r].kind != PIR_OPER_VAL) return false;
                PirValueId rv = rterm->operands[r].u.val;
                uint32_t pi = UINT32_MAX;
                for (uint32_t k = 0u; k < rblk->params.len; ++k) {
                    if (rblk->params.data[k] == rv) {
                        pi = k;
                        break;
                    }
                }
                if (pi == UINT32_MAX || pi >= term->targets[0].arg_count ||
                    term->targets[0].args[pi].kind != PIR_OPER_VAL) {
                    return false;
                }
                ret_vals[r] = term->targets[0].args[pi].u.val;
            }
        }
    } else {
        return false;
    }

    uint32_t pos = term_pos;
    while (pos > 0u) {
        pos--;
        const PirInst *ins = &fn->insts.data[blk->insts.data[pos]];
        if (pir_inst_is_dbg(ins)) continue;
        if (fn_rc > 0u && opt_tc_is_noop_forward(ins)) {
            PirValueId res_v = ins->results[0];
            uint32_t matched = UINT32_MAX;
            for (uint32_t r = 0u; r < fn_rc; ++r) {
                if (ret_vals[r] == res_v) {
                    matched = r;
                    break;
                }
            }
            if (matched != UINT32_MAX && res_v < uc_nvals && use_counts[res_v] == 1u) {
                ret_vals[matched] = ins->operands[0].u.val;
                continue;
            }
            return false;
        }
        if (ins->op != PIR_OP_CALL && ins->op != PIR_OP_CALL_INDIRECT) {
            return false;
        }
        if (pir_inst_result_count(ins) != fn_rc) {
            return false;
        }
        for (uint32_t r = 0u; r < fn_rc; ++r) {
            PirValueId cr = pir_inst_result(ins, r);
            if (cr == PIR_INVALID_ID || cr != ret_vals[r] ||
                cr >= uc_nvals || use_counts[cr] != 1u) {
                return false;
            }
        }
        *out_call_pos = pos;
        return true;
    }
    return false;
}

static bool pir_opt_promote_tailcalls(PirModule *mod, PirFunction *fn,
                                      const PirTargetSpec *target) {
    if (!target || !target->caps.has_tailcall) return false;
    if (!fn->is_defined || fn->naked_asm != NULL || fn->blocks.len == 0u ||
        (fn->attrs & (PIR_FATTR_NAKED | PIR_FATTR_RETURNS_TWICE)) != 0u ||
        fn->is_variadic || fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        return false;
    }
    uint32_t fn_rc = pir_fn_ret_count(fn);
    if (fn_rc > 16u) return false;

    bool has_cand_call = false;
    bool has_dyn_or_va = false;
    bool has_any_alloca = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_dyn_or_va; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
            if (op == PIR_OP_CALL || op == PIR_OP_CALL_INDIRECT) has_cand_call = true;
            if (op == PIR_OP_ALLOCA_PTR) has_any_alloca = true;
            if (op == PIR_OP_ALLOCA || op == PIR_OP_ALLOCA_DYN ||
                op == PIR_OP_STACKSAVE || op == PIR_OP_STACKRESTORE ||
                op == PIR_OP_VA_START) {
                has_dyn_or_va = true;
                break;
            }
        }
    }
    if (!has_cand_call || has_dyn_or_va) return false;
    if (pir_fn_has_returns_twice(mod, fn)) return false;

    if (has_any_alloca) {
        bool *non_esc = pir_fn_find_nonescaping_allocas(mod, fn, true, NULL, NULL, NULL);
        bool has_escaping = false;
        for (uint32_t b = 0u; b < fn->blocks.len && !has_escaping; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (fn->insts.data[iid].op == PIR_OP_ALLOCA_PTR && !non_esc[iid]) {
                    has_escaping = true;
                    break;
                }
            }
        }
        free(non_esc);
        if (has_escaping) return false;
    }

    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    uint32_t uc_nvals = fn->values.len;
    uint32_t *use_counts = pir_fn_build_use_counts(fn);
    bool fn_changed = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        uint32_t call_pos = 0u;
        if (!opt_tc_match_block(fn, blk, fn_rc, use_counts, uc_nvals, &call_pos)) {
            continue;
        }
        PirInstId call_iid = blk->insts.data[call_pos];
        const PirInst *call = &fn->insts.data[call_iid];
        if (call->unwind_lpad_id != 0u ||
            (call->flags & ~(uint32_t)PIR_FLAG_NOUNWIND) != 0u ||
            pir_call_is_returns_twice(mod, call)) {
            continue;
        }

        PirCallingConv callee_cc = PIR_CC_C;
        bool callee_va = false;
        PirType callee_ret_type = tvoid;
        const PirType *callee_ret_types = NULL;
        uint32_t callee_ret_count = 0u;

        if (call->op == PIR_OP_CALL) {
            if (call->operand_count < 1u || call->operands[0].kind != PIR_OPER_SYM ||
                !call->operands[0].u.sym.is_func ||
                call->operands[0].u.sym.offset != 0 ||
                call->operands[0].u.sym.id >= mod->funcs.len) {
                continue;
            }
            if (opt_tc_sym_is_weak_alias(mod, call->operands[0].u.sym.name)) {
                continue;
            }
            uint32_t cid = call->operands[0].u.sym.id;
            const PirFunction *cfn = &mod->funcs.data[cid];
            if (cfn->is_weak_extern) continue;

            if (call->sig_id != PIR_INVALID_ID) {
                if (call->sig_id >= mod->sigs.len) continue;
                const PirSigDef *csig = &mod->sigs.data[call->sig_id];
                if (csig->cc != cfn->cc) continue;
                callee_cc        = csig->cc;
                callee_va        = csig->is_variadic;
                callee_ret_type  = csig->ret_type;
                callee_ret_types = csig->ret_types;
                callee_ret_count = csig->ret_count;
            } else {
                callee_cc        = cfn->cc;
                callee_va        = cfn->is_variadic;
                callee_ret_type  = cfn->ret_type;
                callee_ret_types = cfn->ret_types;
                callee_ret_count = cfn->ret_count;
            }
        } else {
            if (call->operand_count < 1u || call->sig_id >= mod->sigs.len) continue;
            const PirSigDef *csig = &mod->sigs.data[call->sig_id];
            callee_cc        = csig->cc;
            callee_va        = csig->is_variadic;
            callee_ret_type  = csig->ret_type;
            callee_ret_types = csig->ret_types;
            callee_ret_count = csig->ret_count;
        }

        if (callee_cc != PIR_CC_INTERNAL || callee_va) continue;
        uint32_t rcnt = pir_ret_list_count(callee_ret_type, callee_ret_count);
        if (rcnt != fn_rc) continue;
        bool ret_match = true;
        for (uint32_t r = 0u; r < fn_rc; ++r) {
            PirType crt = pir_ret_list_type(callee_ret_type, callee_ret_types, rcnt, r);
            if (!pir_type_eq(crt, pir_fn_ret_type(fn, r))) {
                ret_match = false;
                break;
            }
        }
        if (!ret_match) continue;

        PirInst tc = *call;
        tc.op            = (call->op == PIR_OP_CALL)
                           ? PIR_OP_TAILCALL : PIR_OP_TAILCALL_INDIRECT;
        tc.ty            = tvoid;
        tc.results[0]    = PIR_INVALID_ID;
        tc.results[1]    = PIR_INVALID_ID;
        tc.extra_results = NULL;
        tc.result_count  = 0u;

        if (!opt_tc_is_native_eligible(mod, target, fn, &tc)) {
            continue;
        }

        blk->insts.len = call_pos;
        pir_fn_append_inst(fn, &blk->insts, tc);
        fn_changed = true;
    }

    free(use_counts);
    if (fn_changed) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return fn_changed;
}

bool pir_opt_module(PirModule *mod, const PirTargetSpec *target, int opt_level, PirDiag *diag) {
    if (opt_level <= 0) {
        return true;
    }

    bool need_post_ovf = (target != NULL) &&
                         (!target->caps.has_ovf_ops || !target->caps.has_mul_wide);
    PirTargetSpec opt_tspec;
    const PirTargetSpec *opt_target = target;
    if (need_post_ovf) {
        opt_tspec = *target;
        opt_tspec.caps.has_ovf_ops = true;
        opt_target = &opt_tspec;
    }

    OptPipe pipe;
    memset(&pipe, 0, sizeof(pipe));
    pipe.mod    = mod;
    pipe.target = opt_target;
    pipe.diag   = diag;
    pipe_ensure_fn_state(&pipe);

    bool ok         = false;
    bool aggressive = (opt_level >= 2);
    bool o3         = (opt_level >= 3);

#define OPT_TRY(expr) do { if (!(expr)) goto cleanup; } while (0)

    if (pir_opt_infer_noreturn(mod, opt_target)) {
        pipe_bump_all(&pipe);
    }
    if (pir_opt_infer_readonly(mod, opt_target)) {
        pipe_bump_all(&pipe);
    }
    OPT_TRY(run_simplify_cfg(&pipe, aggressive));
    if (aggressive) OPT_TRY(run_simple(&pipe, pir_opt_norm_mem_ret, NULL));
    if (aggressive) OPT_TRY(run_target(&pipe, pir_opt_promote_readonly_allocas, NULL));
    if (aggressive) OPT_TRY(run_mem2reg_and_small_mem(&pipe, o3, true));
    else            OPT_TRY(run_mem2reg(&pipe, o3));
    if (aggressive) OPT_TRY(run_target(&pipe, pir_opt_divrem_to_mulsub, NULL));
    /* Defer multi-insn Granlund-Montgomery div/rem expansion until after inlining and
     * capture-frame mem2reg so callees stay compact and post-inline range analysis fires. */
    OPT_TRY(run_gvn_ex(&pipe, aggressive, o3, false));
    if (aggressive) OPT_TRY(run_target(&pipe, pir_opt_promote_const_alloca_dyn, NULL));

    if (opt_level >= 2) {
        OPT_TRY(run_dce(&pipe));
        OPT_TRY(run_simplify_cfg(&pipe, true));
        if (pir_opt_specialize_fn_ptrs(mod, opt_target, o3)) {
            pipe_bump_all(&pipe);
            OPT_TRY(verify_after_pass(mod, opt_target, diag, true));
        }
        bool did_inline = pir_opt_inline_ex(mod, opt_target, o3);
        if (did_inline) {
            pipe_bump_all(&pipe);
            OPT_TRY(verify_after_pass(mod, opt_target, diag, true));
        }
        bool did_ipa = pir_opt_ipa_params(mod, opt_target);
        if (did_ipa) {
            pipe_bump_all(&pipe);
            OPT_TRY(verify_after_pass(mod, opt_target, diag, true));
        }
        OPT_TRY(run_simplify_cfg(&pipe, true));
        OPT_TRY(run_simple(&pipe, pir_opt_norm_mem_ret, NULL));
        OPT_TRY(run_target(&pipe, pir_opt_promote_readonly_allocas, NULL));
        OPT_TRY(run_mem2reg_and_small_mem(&pipe, o3, false));
        if (pir_opt_promote_readonly_internal_globals(mod, opt_target)) pipe_bump_all(&pipe);
        OPT_TRY(run_gvn_ex(&pipe, true, o3, !(did_inline || did_ipa)));
        /* Re-run mem2reg + GVN when SROA/inlining/IPA freed previously captured
         * local allocas (e.g. Ada/M2 nested static-link capture frames). */
        if (did_inline || did_ipa) {
            OPT_TRY(run_dce(&pipe));
            OPT_TRY(run_simplify_cfg(&pipe, true));
            OPT_TRY(run_mem2reg(&pipe, o3));
            OPT_TRY(run_gvn_ex(&pipe, true, o3, true));
        }
        OPT_TRY(run_target(&pipe, pir_opt_promote_const_alloca_dyn, NULL));
        if (pir_opt_infer_noreturn(mod, opt_target)) {
            pipe_bump_all(&pipe);
            OPT_TRY(run_simplify_cfg(&pipe, true));
        }
        if (pir_opt_infer_readonly(mod, opt_target)) {
            pipe_bump_all(&pipe);
        }
        OPT_TRY(run_nounwind_and_dead_setjmp(&pipe, o3));
        /* Bounded post-inline IPA+inline fixpoint (up to 3 rounds at -O3, 2 at -O2; early-exit
         * when idle): picks up callees shrunk by post-inline mem2reg/GVN, newly constant-bounded
         * IPA callees across chained helper pipelines (e.g. A*B + 0.01*I), and devirtualized calls. */
        if (did_inline || did_ipa) {
            int max_rounds = o3 ? 3 : 2;
            for (int fix_r = 0; fix_r < max_rounds; ++fix_r) {
                OPT_TRY(run_dce(&pipe));
                OPT_TRY(run_simplify_cfg(&pipe, true));
                bool r_ipa = pir_opt_ipa_params(mod, opt_target);
                if (r_ipa) {
                    pipe_bump_all(&pipe);
                    OPT_TRY(verify_after_pass(mod, opt_target, diag, true));
                    if (pir_opt_promote_readonly_internal_globals(mod, opt_target)) {
                        pipe_bump_all(&pipe);
                    }
                    OPT_TRY(run_simplify_cfg(&pipe, true));
                    OPT_TRY(run_gvn_ex(&pipe, true, o3, true));
                    OPT_TRY(run_simplify_cfg(&pipe, true));
                    OPT_TRY(run_gvn_ex(&pipe, true, o3, true));
                    OPT_TRY(run_target(&pipe, pir_opt_promote_const_alloca_dyn, NULL));
                    OPT_TRY(run_dce(&pipe));
                    OPT_TRY(run_simplify_cfg(&pipe, true));
                }
                bool r_inl = pir_opt_inline_ex(mod, opt_target, o3);
                if (r_inl) {
                    pipe_bump_all(&pipe);
                    OPT_TRY(verify_after_pass(mod, opt_target, diag, true));
                    OPT_TRY(run_simplify_cfg(&pipe, true));
                    OPT_TRY(run_target(&pipe, pir_opt_promote_readonly_allocas, NULL));
                    OPT_TRY(run_mem2reg_and_small_mem(&pipe, o3, false));
                    if (pir_opt_promote_readonly_internal_globals(mod, opt_target)) {
                        pipe_bump_all(&pipe);
                    }
                    OPT_TRY(run_gvn(&pipe, true, o3));
                    OPT_TRY(run_nounwind_and_dead_setjmp(&pipe, o3));
                }
                if (!r_ipa && !r_inl) break;
            }
        }
        OPT_TRY(run_licm(&pipe));
        {
            bool did_unswitch = false;
            OPT_TRY(run_loop_unswitch(&pipe, o3, &did_unswitch));
            if (did_unswitch) {
                OPT_TRY(run_simplify_cfg(&pipe, true));
                OPT_TRY(run_gvn(&pipe, true, o3));
                OPT_TRY(run_dce(&pipe));
                if (o3) {
                    OPT_TRY(run_licm(&pipe));
                }
            }
        }
        /* Prune unreachable dead-switch calls, forward newly non-escaping capture-frame
         * loads, and clean up dead loads before DSE so write-only capture frames (and
         * newly unescaped scalar allocas like elaboration flags) promote cleanly. */
        OPT_TRY(run_simplify_cfg(&pipe, true));
        OPT_TRY(run_gvn(&pipe, true, o3));
        OPT_TRY(run_dce(&pipe));
        {
            bool did_dse = false;
            OPT_TRY(run_dse(&pipe, &did_dse));
            if (did_dse) {
                OPT_TRY(run_dce(&pipe));
                OPT_TRY(run_mem2reg(&pipe, o3));
                OPT_TRY(run_gvn(&pipe, true, o3));
            }
        }
    }

    OPT_TRY(run_dce(&pipe));
    OPT_TRY(run_simplify_cfg(&pipe, aggressive));
    if (opt_level >= 2) {
        bool any_vec = false;
        OPT_TRY(run_loop_vec(&pipe, o3, &any_vec));
        if (any_vec) {
            OPT_TRY(run_gvn(&pipe, true, o3));
            OPT_TRY(run_dce(&pipe));
        }
        OPT_TRY(run_loop_rotate(&pipe));
        OPT_TRY(run_simplify_cfg(&pipe, true));
        OPT_TRY(run_gvn(&pipe, true, o3));
        OPT_TRY(run_simplify_cfg(&pipe, true));
        /* Recognize 8-bit bitwise CRC loops before loop unrolling destroys the loop structure:
         * uses deduplicated 256-entry byte tables at -O3 on 32/64-bit targets, and zero-table
         * GF(2) / 16-entry nibble tables at -O2 or on 8/16-bit MCUs. */
        {
            pipe_ensure_fn_state(&pipe);
            bool any_crc = false;
            for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
                if (pipe_fn_eligible(mod, fi)) {
                    if (pir_opt_crc_loops_ex(mod, &mod->funcs.data[fi], opt_target, o3)) {
                        pipe.fn_st[fi].epoch++;
                        any_crc = true;
                    }
                }
            }
            if (any_crc) {
                OPT_TRY(verify_after_pass(mod, opt_target, diag, true));
            }
        }
        OPT_TRY(run_simplify_cfg(&pipe, true));
        OPT_TRY(run_gvn(&pipe, true, o3));
        OPT_TRY(run_dce(&pipe));
        OPT_TRY(run_licm(&pipe));
        /* Fold single-predecessor preheader block parameters inserted by LICM
         * so constant initial IVs are immediately visible to full loop unrolling. */
        OPT_TRY(run_simplify_cfg(&pipe, true));
        /* Small constant-trip full loop unrolling: 3 rounds at -O3 (<=32 trips, <=420/320 insts),
         * conservative 1 round at -O2 (<=8 trips, <=96 insts). */
        bool wide_regs = pir_target_is_wide_regs(opt_target) ||
                         (opt_target != NULL && opt_target->caps.alloc_fpr >= 20u);
        int max_urounds     = o3 ? 3 : 1;
        uint32_t max_utrips = o3 ? 32u : 8u;
        uint32_t max_uinsts = o3 ? (wide_regs ? 420u : 320u) : 96u;
        bool any_unroll_ever = false;
        for (int uround = 0; uround < max_urounds; ++uround) {
            bool any_unroll = false;
            OPT_TRY(run_loop_unroll(&pipe, max_utrips, max_uinsts, o3, &any_unroll));
            if (!any_unroll) break;
            any_unroll_ever = true;
            OPT_TRY(run_simplify_cfg(&pipe, true));
            /* Fold newly exposed constant indices/offsets and small aggregate copies
             * before post-unroll SROA + mem2reg. */
            OPT_TRY(run_gvn(&pipe, true, o3));
            OPT_TRY(run_mem2reg_and_small_mem(&pipe, o3, false));
            OPT_TRY(run_gvn(&pipe, true, o3));
            OPT_TRY(run_dse(&pipe, NULL));
            OPT_TRY(run_dce(&pipe));
            if (o3 && uround + 1 < max_urounds) {
                if (uround == 0) {
                    OPT_TRY(run_licm(&pipe));
                    bool did_u0 = false;
                    OPT_TRY(run_loop_unswitch(&pipe, true, &did_u0));
                    if (did_u0) {
                        OPT_TRY(run_simplify_cfg(&pipe, true));
                        OPT_TRY(run_gvn(&pipe, true, true));
                        OPT_TRY(run_dce(&pipe));
                        OPT_TRY(run_licm(&pipe));
                    }
                    if (opt_target && opt_target->ptr_bytes == 8u &&
                        opt_target->caps.max_simd_bits >= 128u) {
                        bool any_pvec = false;
                        OPT_TRY(run_loop_vec(&pipe, true, &any_pvec));
                        if (any_pvec) {
                            OPT_TRY(run_gvn(&pipe, true, true));
                            OPT_TRY(run_dce(&pipe));
                        }
                    }
                }
                OPT_TRY(run_loop_rotate(&pipe));
                OPT_TRY(run_simplify_cfg(&pipe, true));
                OPT_TRY(run_gvn(&pipe, true, true));
                OPT_TRY(run_simplify_cfg(&pipe, true));
            }
        }
        if (o3 || (any_unroll_ever && opt_target && opt_target->ptr_bytes == 8u &&
                   opt_target->caps.max_simd_bits >= 128u)) {
            OPT_TRY(run_licm(&pipe));
            bool did_unsw2 = false;
            OPT_TRY(run_loop_unswitch(&pipe, o3, &did_unsw2));
            if (did_unsw2) {
                OPT_TRY(run_simplify_cfg(&pipe, true));
                OPT_TRY(run_gvn(&pipe, true, o3));
                OPT_TRY(run_dce(&pipe));
                OPT_TRY(run_licm(&pipe));
            }
            if ((did_unsw2 || any_unroll_ever) && opt_target &&
                opt_target->ptr_bytes == 8u && opt_target->caps.max_simd_bits >= 128u) {
                bool any_vec2 = false;
                OPT_TRY(run_loop_vec(&pipe, o3, &any_vec2));
                if (any_vec2) {
                    OPT_TRY(run_simplify_cfg(&pipe, true));
                    OPT_TRY(run_gvn(&pipe, true, o3));
                    OPT_TRY(run_dce(&pipe));
                }
            }
        }
        if (o3) {
            bool any_partial = false;
            OPT_TRY(run_target(&pipe, pir_opt_loop_unroll_partial, &any_partial));
            if (any_partial) {
                OPT_TRY(run_gvn(&pipe, true, true));
                OPT_TRY(run_simplify_cfg(&pipe, true));
                OPT_TRY(run_gvn(&pipe, true, true));
                OPT_TRY(run_dse(&pipe, NULL));
                OPT_TRY(run_dce(&pipe));
            }
        }
        OPT_TRY(run_gvn_full(&pipe, true, o3, true, true));
        OPT_TRY(run_licm_ex(&pipe, true));
        OPT_TRY(run_gvn_full(&pipe, true, o3, true, true));
        OPT_TRY(run_nounwind_and_dead_setjmp(&pipe, o3));
        OPT_TRY(run_target(&pipe, pir_opt_reassoc_fast_accum_chains, NULL));
        OPT_TRY(run_dce(&pipe));
        OPT_TRY(run_simplify_cfg(&pipe, true));
        OPT_TRY(run_gvn(&pipe, true, o3));
        OPT_TRY(run_dce(&pipe));
        OPT_TRY(run_simplify_cfg(&pipe, true));
        if (opt_target && opt_target->ptr_bytes == 8u && opt_target->caps.max_simd_bits >= 128u) {
            bool any_slp = false;
            OPT_TRY(run_slp_vec(&pipe, &any_slp));
            if (any_slp) {
                OPT_TRY(run_licm(&pipe));
                OPT_TRY(run_gvn(&pipe, true, o3));
                OPT_TRY(run_dce(&pipe));
            }
        }
        bool any_late_sr = false;
        bool any_divrem  = false;
        OPT_TRY(run_target(&pipe, pir_opt_iv_sr_late, &any_late_sr));
        OPT_TRY(run_target(&pipe, pir_opt_divrem_to_mulsub, &any_divrem));
        if (any_late_sr || any_divrem) {
            OPT_TRY(run_gvn_ex(&pipe, false, false, false));
        }
        OPT_TRY(run_target(&pipe, pir_opt_fma_contract, NULL));
        OPT_TRY(run_dce(&pipe));
        if (o3) {
            bool any_swtd = false;
            OPT_TRY(run_target(&pipe, pir_opt_switch_tail_dup, &any_swtd));
            if (any_swtd) {
                OPT_TRY(run_simplify_cfg(&pipe, true));
                OPT_TRY(run_gvn(&pipe, true, true));
                OPT_TRY(run_dce(&pipe));
            }
        }
    }

    /* Post-opt overflow legalization: expand any surviving *_ovf_* or !has_mul_wide
     * trapping mul ops that GVN could not prove overflow-free. */
    pipe.target = target;
    if (need_post_ovf) {
        bool ovf_changed = false;
        OPT_TRY(pir_legalize_overflow_ops(mod, target, diag, &ovf_changed));
        if (ovf_changed) {
            if (target->caps.max_int_bits > 0u && target->caps.max_int_bits < 64u) {
                OPT_TRY(pir_legalize_i64(mod, target, diag));
            }
            if (target->caps.max_int_bits > 0u && target->caps.max_int_bits < 32u) {
                OPT_TRY(pir_legalize_i32(mod, target, diag));
            }
            for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
                if (pipe_fn_eligible(mod, fi)) {
                    pir_fn_sanitize_dbg_refs(&mod->funcs.data[fi]);
                }
            }
            pipe_bump_all(&pipe);
            OPT_TRY(verify_after_pass(mod, target, diag, true));
            OPT_TRY(run_simplify_cfg(&pipe, aggressive));
            OPT_TRY(run_gvn(&pipe, aggressive, o3));
            OPT_TRY(run_dce(&pipe));
        }
    }

    if (opt_level >= 2) {
        OPT_TRY(run_target(&pipe, pir_opt_promote_const_alloca_dyn, NULL));
        {
            bool any_tc = false;
            OPT_TRY(run_target(&pipe, pir_opt_promote_tailcalls, &any_tc));
            if (any_tc) {
                OPT_TRY(run_dce(&pipe));
                OPT_TRY(run_simplify_cfg(&pipe, false));
            }
        }
        OPT_TRY(run_simple(&pipe, pir_opt_tighten, NULL));
        OPT_TRY(run_target(&pipe, pir_opt_sink_cold, NULL));
        {
            bool did_dse_late = false;
            OPT_TRY(run_dse(&pipe, &did_dse_late));
            if (did_dse_late) {
                OPT_TRY(run_dce(&pipe));
            }
        }
        OPT_TRY(run_target(&pipe, pir_opt_color_alloca_slots, NULL));
        OPT_TRY(run_target(&pipe, pir_opt_sink_dup_isel_ops, NULL));
        OPT_TRY(run_target(&pipe, pir_opt_sink_const_addr, NULL));
        OPT_TRY(run_simple(&pipe, pir_opt_edge_split_ex, NULL));
        {
            bool did_phi_tighten = false;
            OPT_TRY(run_simple(&pipe, pir_opt_phi_tighten, &did_phi_tighten));
            if (did_phi_tighten) {
                OPT_TRY(run_dce(&pipe));
            }
        }
    }

    ok = pir_verify_module(mod, PIR_VERIFY_LIR, target, diag);

#undef OPT_TRY
cleanup:
    free(pipe.fn_st);
    return ok;
}

