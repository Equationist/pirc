/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "ir/verify.h"

bool pir_op_is_tls_sym(const PirModule *mod, const PirOperand *op) {
    if (!mod || !op || op->kind != PIR_OPER_SYM || op->u.sym.is_func || !op->u.sym.name) {
        return false;
    }
    if (op->u.sym.id < mod->globals.len) {
        const PirGlobal *g = &mod->globals.data[op->u.sym.id];
        if (g->name && strcmp(g->name, op->u.sym.name) == 0) {
            return g->seg == PIR_GSEG_TLS;
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->name && strcmp(g->name, op->u.sym.name) == 0) {
            return g->seg == PIR_GSEG_TLS;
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
     * which may trap (e.g. undefined weak extern TLS) and clobbers caller-saved state. */
    for (uint32_t i = 0u; i < ins->operand_count; ++i) {
        if (pir_op_is_tls_sym(mod, &ins->operands[i])) {
            eff |= PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL;
            pure_flags_ok = false;
            break;
        }
    }

    switch (ins->op) {
        case PIR_OP_CONST:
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
                /* Default (flagless) and [sat] saturate cleanly without trapping or UB. */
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

        case PIR_OP_CALL: {
            uint32_t cattrs = 0u;
            PirCabiRetKind cret = PIR_CABI_RET_NONE;
            if (ins->sig_id < mod->sigs.len) {
                cattrs = mod->sigs.data[ins->sig_id].attrs;
                cret   = mod->sigs.data[ins->sig_id].cabi_ret.kind;
            } else if (ins->operand_count >= 1u &&
                       ins->operands[0].kind == PIR_OPER_SYM &&
                       ins->operands[0].u.sym.is_func &&
                       ins->operands[0].u.sym.id < mod->funcs.len) {
                cattrs = mod->funcs.data[ins->operands[0].u.sym.id].attrs;
                cret   = mod->funcs.data[ins->operands[0].u.sym.id].cabi_ret.kind;
            }
            if ((cattrs & PIR_FATTR_READONLY) != 0u &&
                (cattrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) == 0u &&
                cret == PIR_CABI_RET_NONE) {
                eff |= PIR_EFF_MAY_READ_MEM | PIR_EFF_REAL_CALL;
                if ((cattrs & PIR_FATTR_NOUNWIND) == 0u &&
                    (ins->flags & PIR_FLAG_NOUNWIND) == 0u) {
                    eff |= PIR_EFF_MAY_TRAP;
                }
            } else {
                eff |= PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM |
                       PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL;
            }
            break;
        }

        case PIR_OP_CALL_INDIRECT: {
            uint32_t cattrs = (ins->sig_id < mod->sigs.len) ? mod->sigs.data[ins->sig_id].attrs : 0u;
            PirCabiRetKind cret = (ins->sig_id < mod->sigs.len)
                                      ? mod->sigs.data[ins->sig_id].cabi_ret.kind
                                      : PIR_CABI_RET_NONE;
            if ((cattrs & PIR_FATTR_READONLY) != 0u &&
                (cattrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) == 0u &&
                cret == PIR_CABI_RET_NONE) {
                eff |= PIR_EFF_MAY_READ_MEM | PIR_EFF_REAL_CALL;
                if ((cattrs & PIR_FATTR_NOUNWIND) == 0u &&
                    (ins->flags & PIR_FLAG_NOUNWIND) == 0u) {
                    eff |= PIR_EFF_MAY_TRAP;
                }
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
        case PIR_OP_ASSUME:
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

bool pir_is_returns_twice_name(const char *cn) {
    if (!cn) return false;
    return strcmp(cn, "__pir_setjmp") == 0 || strcmp(cn, "setjmp") == 0 ||
           strcmp(cn, "_setjmp") == 0 || strcmp(cn, "sigsetjmp") == 0 ||
           strcmp(cn, "__sigsetjmp") == 0 || strcmp(cn, "__setjmp") == 0 ||
           strcmp(cn, "vfork") == 0 || strcmp(cn, "getcontext") == 0 ||
           strcmp(cn, "savectx") == 0;
}

uint32_t pir_mod_find_func(const PirModule *mod, const PirOperand *sym_op) {
    if (!mod || !sym_op || sym_op->kind != PIR_OPER_SYM || !sym_op->u.sym.name) {
        return PIR_INVALID_ID;
    }
    if (sym_op->u.sym.is_func && sym_op->u.sym.id < mod->funcs.len) {
        const PirFunction *f = &mod->funcs.data[sym_op->u.sym.id];
        if (f->name && strcmp(f->name, sym_op->u.sym.name) == 0) {
            return sym_op->u.sym.id;
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (mod->funcs.data[i].name && strcmp(mod->funcs.data[i].name, sym_op->u.sym.name) == 0) {
            return i;
        }
    }
    return PIR_INVALID_ID;
}

bool pir_call_is_returns_twice(const PirModule *mod, const PirInst *ins) {
    if (!ins || ins->op != PIR_OP_CALL || ins->operand_count < 1u ||
        ins->operands[0].kind != PIR_OPER_SYM) {
        return false;
    }
    if (pir_is_returns_twice_name(ins->operands[0].u.sym.name)) return true;
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    return fi != PIR_INVALID_ID && (mod->funcs.data[fi].attrs & PIR_FATTR_RETURNS_TWICE) != 0u;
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
    if (op.kind == PIR_OPER_VAL) {
        if (!fn || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op != PIR_OP_CONST || d->operand_count != 1u) return false;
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
            pir_ops_resolve_alias(alias, nvals, ins->targets[0].args, ins->targets[0].arg_count);
            pir_ops_resolve_alias(alias, nvals, ins->targets[1].args, ins->targets[1].arg_count);
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                pir_ops_resolve_alias(alias, nvals, ins->switch_cases[c].target.args,
                                      ins->switch_cases[c].target.arg_count);
            }
        }
    }
}

void pir_inst_clear_spec_flags(PirInst *ins) {
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) &&
        (ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) != 0u) {
        ins->flags &= ~(uint32_t)(PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U);
        ins->flags |= PIR_FLAG_WRAP;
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
    if (op.kind == PIR_OPER_VAL && fn && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
            (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE)) {
            return d->ty.kind == PIR_TYPE_SCALAR;
        }
        if ((d->op >= PIR_OP_ADD_OVF_S && d->op <= PIR_OP_MUL_OVF_U) ||
            d->op == PIR_OP_ADD_CARRY || d->op == PIR_OP_SUB_BORROW) {
            return d->results[1] == op.u.val;
        }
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
                   a.u.imm_float.bits == b.u.imm_float.bits;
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

static bool verify_after_pass(const PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
#ifdef PIR_VERIFY_ALL
    return pir_verify_module(mod, PIR_VERIFY_LIR, target, diag);
#else
    (void)mod; (void)target; (void)diag;
    return true;
#endif
}

typedef void (*FnPassSimple)(PirModule *, PirFunction *);
typedef void (*FnPassTarget)(PirModule *, PirFunction *, const PirTargetSpec *);

static bool run_simple(PirModule *mod, const PirTargetSpec *target, PirDiag *diag, FnPassSimple p) {
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm == NULL) {
            p(mod, &mod->funcs.data[fi]);
        }
    }
    return verify_after_pass(mod, target, diag);
}

static bool run_target(PirModule *mod, const PirTargetSpec *target, PirDiag *diag, FnPassTarget p) {
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm == NULL) {
            p(mod, &mod->funcs.data[fi], target);
        }
    }
    return verify_after_pass(mod, target, diag);
}

static void mark_func_alive_by_name(const PirModule *mod, const char *name,
                                    bool *alive, uint32_t *wl, uint32_t *wl_len) {
    if (!name) return;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (!alive[fi] && mod->funcs.data[fi].is_defined &&
            mod->funcs.data[fi].name && strcmp(mod->funcs.data[fi].name, name) == 0) {
            alive[fi] = true;
            wl[(*wl_len)++] = fi;
        }
    }
}

static void mark_func_ops_alive(const PirModule *mod, const PirOperand *ops, uint32_t n,
                                bool *alive, uint32_t *wl, uint32_t *wl_len) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_SYM) {
            uint32_t cid = pir_mod_find_func(mod, &ops[i]);
            if (cid < mod->funcs.len && !alive[cid] && mod->funcs.data[cid].is_defined) {
                alive[cid] = true;
                wl[(*wl_len)++] = cid;
            }
        }
    }
}

/* Prune defined PIR_LINK_INTERNAL functions that are unreachable from all external
 * roots (non-internal functions, main, naked/custom-section functions, aliases,
 * global initializers, and module-level assembly). */
void pir_opt_prune_dead_internal_funcs(PirModule *mod) {
    uint32_t nfuncs = mod->funcs.len;
    if (nfuncs == 0u) return;

    bool has_internal_def = false;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->linkage == PIR_LINK_INTERNAL) {
            has_internal_def = true;
            break;
        }
    }
    if (!has_internal_def) return;

    bool     *alive = (bool *)calloc(nfuncs, sizeof(bool));
    uint32_t *wl    = (uint32_t *)malloc(nfuncs * sizeof(uint32_t));
    if (!alive || !wl) abort();
    uint32_t wl_len = 0u;

    /* 1. Root live functions: non-internal, naked, custom-section, main, or mentioned in module asm. */
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        bool is_root = (fn->linkage != PIR_LINK_INTERNAL) ||
                       (fn->naked_asm != NULL) ||
                       ((fn->attrs & PIR_FATTR_NAKED) != 0u) ||
                       (fn->section != NULL) ||
                       (fn->name != NULL && strcmp(fn->name, "main") == 0);
        if (!is_root && fn->name != NULL && mod->module_asms.len > 0u) {
            for (uint32_t ai = 0u; ai < mod->module_asms.len; ++ai) {
                if (mod->module_asms.data[ai] && strstr(mod->module_asms.data[ai], fn->name) != NULL) {
                    is_root = true;
                    break;
                }
            }
        }
        if (is_root && !alive[fi]) {
            alive[fi] = true;
            wl[wl_len++] = fi;
        }
    }

    /* 2. Functions referenced by aliases or global initializers. */
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        mark_func_alive_by_name(mod, mod->aliases.data[ai].target, alive, wl, &wl_len);
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            const PirGlobalItem *it = &g->items[k];
            if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
                mark_func_alive_by_name(mod, it->sym_name, alive, wl, &wl_len);
                if (it->kind == PIR_GITEM_REL32) {
                    mark_func_alive_by_name(mod, it->rel_base, alive, wl, &wl_len);
                }
            }
        }
    }

    /* 3. Transitive reachability across all live functions' instructions and branch args. */
    uint32_t head = 0u;
    while (head < wl_len) {
        const PirFunction *fn = &mod->funcs.data[wl[head++]];
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                mark_func_ops_alive(mod, ins->operands, ins->operand_count, alive, wl, &wl_len);
                mark_func_ops_alive(mod, ins->targets[0].args, ins->targets[0].arg_count,
                                    alive, wl, &wl_len);
                mark_func_ops_alive(mod, ins->targets[1].args, ins->targets[1].arg_count,
                                    alive, wl, &wl_len);
                for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                    mark_func_ops_alive(mod, ins->switch_cases[c].target.args,
                                        ins->switch_cases[c].target.arg_count,
                                        alive, wl, &wl_len);
                }
            }
        }
    }

    /* 4. Turn dead defined internal functions into unreferenced extern declarations so
     * verifier, optimizer, and assembly emission all skip them cleanly without shifting IDs. */
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->linkage == PIR_LINK_INTERNAL && !alive[fi]) {
            fn->is_defined     = false;
            fn->linkage        = PIR_LINK_EXTERN;
            fn->is_weak_extern = false;
        }
    }

    free(wl);
    free(alive);
}

bool pir_opt_module(PirModule *mod, const PirTargetSpec *target, int opt_level, PirDiag *diag) {
    if (opt_level <= 0) {
        return true;
    }

    if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
    if (!run_target(mod, target, diag, pir_opt_mem2reg))      return false;
    if (!run_target(mod, target, diag, pir_opt_gvn))          return false;

    if (opt_level >= 2) {
        if (!run_simple(mod, target, diag, pir_opt_dce))          return false;
        if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
        pir_opt_inline(mod, target);
        if (!verify_after_pass(mod, target, diag))                return false;
        if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
        if (!run_target(mod, target, diag, pir_opt_mem2reg))      return false;
        if (!run_target(mod, target, diag, pir_opt_gvn))          return false;
        if (!run_target(mod, target, diag, pir_opt_licm))         return false;
        if (!run_target(mod, target, diag, pir_opt_dse))          return false;
        if (!run_target(mod, target, diag, pir_opt_gvn))          return false;
    }

    if (!run_simple(mod, target, diag, pir_opt_dce))          return false;
    if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
    if (opt_level >= 2) {
        if (!run_target(mod, target, diag, pir_opt_loop_vec))     return false;
        if (!run_target(mod, target, diag, pir_opt_gvn))          return false;
        if (!run_simple(mod, target, diag, pir_opt_dce))          return false;
        if (!run_simple(mod, target, diag, pir_opt_loop_rotate))  return false;
        if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
        if (!run_target(mod, target, diag, pir_opt_gvn))          return false;
        if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
        if (!run_target(mod, target, diag, pir_opt_licm))         return false;
        if (!run_target(mod, target, diag, pir_opt_dse))          return false;
        if (!run_simple(mod, target, diag, pir_opt_dce))          return false;
    }
    if (!run_simple(mod, target, diag, pir_opt_edge_split))   return false;

    return pir_verify_module(mod, PIR_VERIFY_LIR, target, diag);
}
