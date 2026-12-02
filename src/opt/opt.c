/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "ir/verify.h"
#include "lower/lower.h"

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

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT: {
            uint32_t cattrs = 0u;
            PirCabiRetKind cret = PIR_CABI_RET_NONE;
            if (ins->sig_id < mod->sigs.len) {
                cattrs = mod->sigs.data[ins->sig_id].attrs;
                cret   = mod->sigs.data[ins->sig_id].cabi_ret.kind;
            } else if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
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

uint32_t pir_scalar_int_bits(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR) return 0u;
    if (ty.u.scalar == PIR_SCALAR_I8)   return 8u;
    if (ty.u.scalar == PIR_SCALAR_I16)  return 16u;
    if (ty.u.scalar == PIR_SCALAR_I32)  return 32u;
    if (ty.u.scalar == PIR_SCALAR_I64 || ty.u.scalar == PIR_SCALAR_IPTR) return 64u;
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

static bool ops_contain_val(const PirOperand *ops, uint32_t n, PirValueId v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val == v) return true;
    }
    return false;
}

bool pir_inst_uses_val(const PirInst *ins, PirValueId v) {
    if (ops_contain_val(ins->operands, ins->operand_count, v)) return true;
    if (ops_contain_val(ins->targets[0].args, ins->targets[0].arg_count, v)) return true;
    if (ops_contain_val(ins->targets[1].args, ins->targets[1].arg_count, v)) return true;
    for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
        if (ops_contain_val(ins->switch_cases[c].target.args,
                            ins->switch_cases[c].target.arg_count, v)) {
            return true;
        }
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
            bump_use_ops(uc, nvals, ins->operands, ins->operand_count);
            bump_use_ops(uc, nvals, ins->targets[0].args, ins->targets[0].arg_count);
            bump_use_ops(uc, nvals, ins->targets[1].args, ins->targets[1].arg_count);
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                bump_use_ops(uc, nvals, ins->switch_cases[c].target.args,
                             ins->switch_cases[c].target.arg_count);
            }
        }
    }
    return uc;
}

PirInstId *pir_build_alloca_roots(const PirFunction *fn, bool *has_any_out) {
    uint32_t nvals = fn->values.len;
    PirInstId *root = (PirInstId *)malloc((nvals > 0u ? nvals : 1u) * sizeof(PirInstId));
    if (!root) abort();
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
        bool changed = true;
        while (changed) {
            changed = false;
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_BITCAST) &&
                        ins->results[0] < nvals && root[ins->results[0]] == PIR_INVALID_ID &&
                        ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        root[ins->operands[0].u.val] != PIR_INVALID_ID) {
                        root[ins->results[0]] = root[ins->operands[0].u.val];
                        changed = true;
                    }
                }
            }
        }
    }
    if (has_any_out) *has_any_out = has_any;
    return root;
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

static void pir_opt_divrem_to_mulsub(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target || target->caps.has_hw_div || target->caps.max_int_bits == 0u ||
        target->caps.max_int_bits > 16u) {
        return;
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirInstIdVec out = {0};
        uint32_t n = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < n; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst copy  = fn->insts.data[iid];
            if ((copy.op == PIR_OP_REM_U || copy.op == PIR_OP_REM_S) &&
                copy.operand_count == 2u && copy.results[0] != PIR_INVALID_ID &&
                copy.ty.kind == PIR_TYPE_SCALAR &&
                (copy.ty.u.scalar == PIR_SCALAR_I16 || copy.ty.u.scalar == PIR_SCALAR_I8)) {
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
                    mul.flags         = PIR_FLAG_WRAP;
                    mul.operand_count = 2u;
                    mul.operands      = pir_alloc_ops(mod, 2u);
                    mul.operands[0]   = pir_op_val(qval, copy.ty);
                    mul.operands[1]   = copy.operands[1];
                    mul.results[0]    = pir_fn_new_val(mod, fn, "dm_p", copy.ty, b, PIR_INVALID_ID, 0u);
                    pir_fn_append_inst(fn, &out, mul);

                    PirInst sub = pir_make_inst(PIR_OP_SUB, copy.ty, ln, lc);
                    sub.flags         = PIR_FLAG_WRAP;
                    sub.operand_count = 2u;
                    sub.operands      = pir_alloc_ops(mod, 2u);
                    sub.operands[0]   = copy.operands[0];
                    sub.operands[1]   = pir_op_val(mul.results[0], copy.ty);
                    sub.results[0]    = copy.results[0];
                    pir_fn_append_inst(fn, &out, sub);
                    continue;
                }
            }
            PIR_VEC_PUSH(&out, iid);
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = out;
    }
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
        bool any_vec = false;
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm == NULL) {
                if (pir_opt_loop_vec(mod, &mod->funcs.data[fi], target)) any_vec = true;
            }
        }
        if (any_vec) {
            if (!verify_after_pass(mod, target, diag))            return false;
            if (!run_target(mod, target, diag, pir_opt_gvn))      return false;
            if (!run_simple(mod, target, diag, pir_opt_dce))      return false;
        }
        if (!run_simple(mod, target, diag, pir_opt_loop_rotate))  return false;
        if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
        if (!run_target(mod, target, diag, pir_opt_gvn))          return false;
        if (!run_simple(mod, target, diag, pir_opt_simplify_cfg)) return false;
        if (!run_target(mod, target, diag, pir_opt_licm))         return false;
        if (!run_target(mod, target, diag, pir_opt_dse))          return false;
        if (!run_target(mod, target, diag, pir_opt_divrem_to_mulsub)) return false;
        if (!run_simple(mod, target, diag, pir_opt_dce))          return false;
    }
    if (!run_simple(mod, target, diag, pir_opt_edge_split))   return false;

    return pir_verify_module(mod, PIR_VERIFY_LIR, target, diag);
}

/* =========================================================================
 * Pre-Legalization i32/i64 -> i16 Width-Narrowing Pass (16-bit Targets Only)
 * ========================================================================= */

static bool narrow_is_sc(PirType t, PirScalarType sc) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == sc;
}

static bool narrow_const_u64(const PirFunction *fn, const PirInstId *def_inst, uint32_t orig_nvals,
                             PirOperand op, uint64_t *out) {
    if (op.kind == PIR_OPER_IMM_INT) {
        *out = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && def_inst[op.u.val] != PIR_INVALID_ID) {
        const PirInst *d = &fn->insts.data[def_inst[op.u.val]];
        if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_IMM_INT) {
            const PirOperand *im = &d->operands[0];
            *out = im->u.imm_int.is_negative ? (UINT64_C(0) - im->u.imm_int.lo) : im->u.imm_int.lo;
            return true;
        }
    }
    return false;
}

static bool narrow_match_zext16(const PirFunction *fn, const PirInstId *def_inst, uint32_t orig_nvals,
                                PirOperand op, PirOperand *src_out, uint8_t *ext8_out) {
    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    uint64_t cv = 0u;
    if (narrow_const_u64(fn, def_inst, orig_nvals, op, &cv)) {
        if ((cv & UINT64_C(0xFFFFFFFF)) <= UINT64_C(0xFFFF)) {
            *src_out  = pir_op_imm_i((uint16_t)(cv & 0xFFFFu), false, t16);
            *ext8_out = 0u;
            return true;
        }
        return false;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && def_inst[op.u.val] != PIR_INVALID_ID) {
        const PirInst *d = &fn->insts.data[def_inst[op.u.val]];
        if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
            if (narrow_is_sc(d->operands[0].type, PIR_SCALAR_I16)) {
                *src_out  = d->operands[0];
                *ext8_out = 0u;
                return true;
            }
            if (narrow_is_sc(d->operands[0].type, PIR_SCALAR_I8)) {
                *src_out  = d->operands[0];
                *ext8_out = 1u; /* zext.i16 */
                return true;
            }
        }
    }
    return false;
}

static bool narrow_match_sext16(const PirFunction *fn, const PirInstId *def_inst, uint32_t orig_nvals,
                                PirOperand op, PirOperand *src_out, uint8_t *ext8_out) {
    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    uint64_t cv = 0u;
    if (narrow_const_u64(fn, def_inst, orig_nvals, op, &cv)) {
        int32_t sv = (int32_t)(uint32_t)(cv & UINT64_C(0xFFFFFFFF));
        if (sv >= -32768 && sv <= 32767) {
            *src_out  = pir_op_imm_i((uint16_t)(uint32_t)sv, false, t16);
            *ext8_out = 0u;
            return true;
        }
        return false;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && def_inst[op.u.val] != PIR_INVALID_ID) {
        const PirInst *d = &fn->insts.data[def_inst[op.u.val]];
        if (d->op == PIR_OP_SEXT && d->operand_count == 1u) {
            if (narrow_is_sc(d->operands[0].type, PIR_SCALAR_I16)) {
                *src_out  = d->operands[0];
                *ext8_out = 0u;
                return true;
            }
            if (narrow_is_sc(d->operands[0].type, PIR_SCALAR_I8)) {
                *src_out  = d->operands[0];
                *ext8_out = 2u; /* sext.i16 */
                return true;
            }
        }
        if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
            narrow_is_sc(d->operands[0].type, PIR_SCALAR_I8)) {
            *src_out  = d->operands[0];
            *ext8_out = 1u; /* zext.i16 fits in signed i16 [0..255] */
            return true;
        }
    }
    return false;
}

static PirOperand narrow_materialize_ext(PirModule *mod, PirFunction *fn, PirBlockId b,
                                         PirInstIdVec *out, PirOperand src, uint8_t ext8,
                                         uint32_t ln, uint32_t lc) {
    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    if (ext8 == 0u) return src;
    if (src.kind == PIR_OPER_IMM_INT) {
        uint64_t cv = src.u.imm_int.is_negative ? (UINT64_C(0) - src.u.imm_int.lo) : src.u.imm_int.lo;
        uint16_t v16 = (ext8 == 2u) ? (uint16_t)(int16_t)(int8_t)(cv & 0xFFu) : (uint16_t)(cv & 0xFFu);
        return pir_op_imm_i(v16, false, t16);
    }
    if (src.kind == PIR_OPER_UNDEF) {
        PirOperand u;
        memset(&u, 0, sizeof(u));
        u.kind = PIR_OPER_UNDEF;
        u.type = t16;
        return u;
    }
    PirInst ex = pir_make_inst(ext8 == 2u ? PIR_OP_SEXT : PIR_OP_ZEXT, t16, ln, lc);
    ex.operand_count = 1u;
    ex.operands      = pir_alloc_ops(mod, 1u);
    ex.operands[0]   = src;
    ex.results[0]    = pir_fn_new_val(mod, fn, "nw_e", t16, b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, ex);
    return pir_op_val(ex.results[0], t16);
}

static PirOperand narrow_materialize_trunc16(PirModule *mod, PirFunction *fn, PirBlockId b,
                                             PirInstIdVec *out, const PirInstId *def_inst,
                                             uint32_t orig_nvals, PirOperand op,
                                             uint32_t ln, uint32_t lc) {
    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    uint64_t cv = 0u;
    if (narrow_const_u64(fn, def_inst, orig_nvals, op, &cv)) {
        return pir_op_imm_i((uint16_t)(cv & 0xFFFFu), false, t16);
    }
    if (op.kind == PIR_OPER_UNDEF) {
        PirOperand u;
        memset(&u, 0, sizeof(u));
        u.kind = PIR_OPER_UNDEF;
        u.type = t16;
        return u;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && def_inst[op.u.val] != PIR_INVALID_ID) {
        const PirInst *d = &fn->insts.data[def_inst[op.u.val]];
        if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
            if (narrow_is_sc(d->operands[0].type, PIR_SCALAR_I16)) {
                return d->operands[0];
            }
            if (narrow_is_sc(d->operands[0].type, PIR_SCALAR_I8)) {
                uint8_t mode = (d->op == PIR_OP_SEXT) ? 2u : 1u;
                return narrow_materialize_ext(mod, fn, b, out, d->operands[0], mode, ln, lc);
            }
        }
    }
    PirInst tr = pir_make_inst(PIR_OP_TRUNC, t16, ln, lc);
    tr.operand_count = 1u;
    tr.operands      = pir_alloc_ops(mod, 1u);
    tr.operands[0]   = op;
    tr.results[0]    = pir_fn_new_val(mod, fn, "nw_t", t16, b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, tr);
    return pir_op_val(tr.results[0], t16);
}

static PirOpcode narrow_cmp_to_unsigned(PirOpcode op) {
    if (op == PIR_OP_CMP_LT_S) return PIR_OP_CMP_LT_U;
    if (op == PIR_OP_CMP_LE_S) return PIR_OP_CMP_LE_U;
    if (op == PIR_OP_CMP_GT_S) return PIR_OP_CMP_GT_U;
    if (op == PIR_OP_CMP_GE_S) return PIR_OP_CMP_GE_U;
    return op;
}

static bool narrow_i32_to_i16_func(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    uint32_t orig_nvals = fn->values.len;
    if (orig_nvals == 0u || fn->blocks.len == 0u) return false;

    PirInstId  *def_inst      = (PirInstId *)malloc(orig_nvals * sizeof(PirInstId));
    uint32_t   *use_cnt       = (uint32_t *)calloc(orig_nvals, sizeof(uint32_t));
    bool       *non_trunc_use = (bool *)calloc(orig_nvals, sizeof(bool));
    PirValueId *alias         = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
    if (!def_inst || !use_cnt || !non_trunc_use || !alias) abort();
    for (uint32_t v = 0u; v < orig_nvals; ++v) {
        def_inst[v] = PIR_INVALID_ID;
        alias[v]    = PIR_INVALID_ID;
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < orig_nvals) def_inst[rv] = iid;
            }
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
            bool is_narrow_trunc = (ins->op == PIR_OP_TRUNC &&
                                    (narrow_is_sc(ins->ty, PIR_SCALAR_I16) ||
                                     narrow_is_sc(ins->ty, PIR_SCALAR_I8)));
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < orig_nvals) {
                    PirValueId uv = ins->operands[k].u.val;
                    use_cnt[uv]++;
                    if (!is_narrow_trunc) non_trunc_use[uv] = true;
                }
            }
            for (uint32_t ti = 0u; ti < 2u; ++ti) {
                for (uint32_t k = 0u; k < ins->targets[ti].arg_count; ++k) {
                    if (ins->targets[ti].args[k].kind == PIR_OPER_VAL &&
                        ins->targets[ti].args[k].u.val < orig_nvals) {
                        PirValueId uv = ins->targets[ti].args[k].u.val;
                        use_cnt[uv]++;
                        non_trunc_use[uv] = true;
                    }
                }
            }
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                const PirBranchTarget *bt = &ins->switch_cases[c].target;
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < orig_nvals) {
                        PirValueId uv = bt->args[k].u.val;
                        use_cnt[uv]++;
                        non_trunc_use[uv] = true;
                    }
                }
            }
        }
    }

    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    bool changed = false;
    bool has_alias = false;
    const uint32_t no_trap_mask = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U |
                                  PIR_FLAG_UNSAFE | PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirInstIdVec out = {0};
        uint32_t n = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < n; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst copy  = fn->insts.data[iid];
            uint32_t ln = copy.src_line, lc = copy.loc_idx;

            /* Rule 0: Fold trunc.i16(zext/sext(x: i16|i8)) and trunc.i8(zext/sext(x: i16|i8)). */
            if (copy.op == PIR_OP_TRUNC && copy.operand_count == 1u &&
                copy.results[0] < orig_nvals &&
                (narrow_is_sc(copy.ty, PIR_SCALAR_I16) || narrow_is_sc(copy.ty, PIR_SCALAR_I8)) &&
                copy.operands[0].kind == PIR_OPER_VAL && copy.operands[0].u.val < orig_nvals &&
                def_inst[copy.operands[0].u.val] != PIR_INVALID_ID) {
                const PirInst *d = &fn->insts.data[def_inst[copy.operands[0].u.val]];
                if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) && d->operand_count == 1u) {
                    PirOperand src = d->operands[0];
                    if (pir_type_eq(src.type, copy.ty) && src.kind == PIR_OPER_VAL &&
                        src.u.val != copy.results[0]) {
                        alias[copy.results[0]] = src.u.val;
                        has_alias = true;
                        changed = true;
                        continue;
                    }
                    if (narrow_is_sc(copy.ty, PIR_SCALAR_I16) &&
                        narrow_is_sc(src.type, PIR_SCALAR_I8) && src.kind == PIR_OPER_VAL) {
                        PirInst ex = pir_make_inst(d->op, t16, ln, lc);
                        ex.operand_count = 1u;
                        ex.operands      = pir_alloc_ops(mod, 1u);
                        ex.operands[0]   = src;
                        ex.results[0]    = copy.results[0];
                        pir_fn_append_inst(fn, &out, ex);
                        changed = true;
                        continue;
                    }
                    if (narrow_is_sc(copy.ty, PIR_SCALAR_I8) &&
                        narrow_is_sc(src.type, PIR_SCALAR_I16) && src.kind == PIR_OPER_VAL) {
                        PirInst tr = pir_make_inst(PIR_OP_TRUNC, copy.ty, ln, lc);
                        tr.operand_count = 1u;
                        tr.operands      = pir_alloc_ops(mod, 1u);
                        tr.operands[0]   = src;
                        tr.results[0]    = copy.results[0];
                        pir_fn_append_inst(fn, &out, tr);
                        changed = true;
                        continue;
                    }
                }
            }

            /* Rule D: Shrink ptr_add.i64 / ptr_add.i32 -> ptr_add.i16 on 16-bit pointer targets. */
            if (copy.op == PIR_OP_PTR_ADD && target->ptr_bytes == 2u &&
                copy.operand_count == 2u &&
                (narrow_is_sc(copy.ty, PIR_SCALAR_I64) || narrow_is_sc(copy.ty, PIR_SCALAR_I32))) {
                PirOperand idx16 = narrow_materialize_trunc16(mod, fn, b, &out, def_inst, orig_nvals,
                                                              copy.operands[1], ln, lc);
                PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, t16, ln, lc);
                pa.flags         = copy.flags;
                pa.operand_count = 2u;
                pa.operands      = pir_alloc_ops(mod, 2u);
                pa.operands[0]   = copy.operands[0];
                pa.operands[1]   = idx16;
                pa.results[0]    = copy.results[0];
                pir_fn_append_inst(fn, &out, pa);
                changed = true;
                continue;
            }

            /* Rule A: Shrink div_s/div_u/rem_s/rem_u.i32 -> i16. */
            if (narrow_is_sc(copy.ty, PIR_SCALAR_I32) &&
                (copy.op == PIR_OP_DIV_S || copy.op == PIR_OP_DIV_U ||
                 copy.op == PIR_OP_REM_S || copy.op == PIR_OP_REM_U) &&
                copy.operand_count == 2u && copy.results[0] != PIR_INVALID_ID) {
                PirOperand a16, b16;
                uint8_t ae = 0u, be = 0u;
                if (narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae) &&
                    narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[1], &b16, &be)) {
                    /* Both operands are in [0, 65535] -> unsigned 16-bit div/rem is exact for both _u and _s! */
                    a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                    b16 = narrow_materialize_ext(mod, fn, b, &out, b16, be, ln, lc);
                    PirOpcode nop = (copy.op == PIR_OP_DIV_S || copy.op == PIR_OP_DIV_U)
                                    ? PIR_OP_DIV_U : PIR_OP_REM_U;
                    PirInst dv = pir_make_inst(nop, t16, ln, lc);
                    dv.flags         = copy.flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE);
                    dv.operand_count = 2u;
                    dv.operands      = pir_alloc_ops(mod, 2u);
                    dv.operands[0]   = a16;
                    dv.operands[1]   = b16;
                    dv.results[0]    = pir_fn_new_val(mod, fn, "nw_d", t16, b, PIR_INVALID_ID, 0u);
                    pir_fn_append_inst(fn, &out, dv);

                    PirInst zx = pir_make_inst(PIR_OP_ZEXT, copy.ty, ln, lc);
                    zx.operand_count = 1u;
                    zx.operands      = pir_alloc_ops(mod, 1u);
                    zx.operands[0]   = pir_op_val(dv.results[0], t16);
                    zx.results[0]    = copy.results[0];
                    pir_fn_append_inst(fn, &out, zx);
                    changed = true;
                    continue;
                }
                if ((copy.op == PIR_OP_DIV_S || copy.op == PIR_OP_REM_S) &&
                    narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae) &&
                    narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[1], &b16, &be)) {
                    /* Guard against INT16_MIN / -1 (which doesn't overflow in i32 but does in i16). */
                    uint64_t ca = 0u, cb = 0u;
                    bool safe_s = (narrow_const_u64(fn, def_inst, orig_nvals, copy.operands[1], &cb) &&
                                   (int32_t)(uint32_t)cb != -1) ||
                                  (narrow_const_u64(fn, def_inst, orig_nvals, copy.operands[0], &ca) &&
                                   (int32_t)(uint32_t)ca != -32768);
                    if (safe_s) {
                        a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                        b16 = narrow_materialize_ext(mod, fn, b, &out, b16, be, ln, lc);
                        PirInst dv = pir_make_inst(copy.op, t16, ln, lc);
                        dv.flags         = copy.flags & (PIR_FLAG_TRAP | PIR_FLAG_WRAP | PIR_FLAG_UNSAFE);
                        dv.operand_count = 2u;
                        dv.operands      = pir_alloc_ops(mod, 2u);
                        dv.operands[0]   = a16;
                        dv.operands[1]   = b16;
                        dv.results[0]    = pir_fn_new_val(mod, fn, "nw_ds", t16, b, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &out, dv);

                        PirInst sx = pir_make_inst(PIR_OP_SEXT, copy.ty, ln, lc);
                        sx.operand_count = 1u;
                        sx.operands      = pir_alloc_ops(mod, 1u);
                        sx.operands[0]   = pir_op_val(dv.results[0], t16);
                        sx.results[0]    = copy.results[0];
                        pir_fn_append_inst(fn, &out, sx);
                        changed = true;
                        continue;
                    }
                }
            }

            /* Rule B: Shrink cmp_*.i32 of two zext16 or two sext16 operands -> cmp_*.i16. */
            if (narrow_is_sc(copy.ty, PIR_SCALAR_I32) &&
                copy.op >= PIR_OP_CMP_EQ && copy.op <= PIR_OP_CMP_GE_U &&
                copy.operand_count == 2u && copy.results[0] != PIR_INVALID_ID) {
                PirOperand a16, b16;
                uint8_t ae = 0u, be = 0u;
                if (narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae) &&
                    narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[1], &b16, &be)) {
                    a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                    b16 = narrow_materialize_ext(mod, fn, b, &out, b16, be, ln, lc);
                    PirInst cmp = pir_make_inst(narrow_cmp_to_unsigned(copy.op), t16, ln, lc);
                    cmp.operand_count = 2u;
                    cmp.operands      = pir_alloc_ops(mod, 2u);
                    cmp.operands[0]   = a16;
                    cmp.operands[1]   = b16;
                    cmp.results[0]    = copy.results[0];
                    pir_fn_append_inst(fn, &out, cmp);
                    changed = true;
                    continue;
                }
                if (narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae) &&
                    narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[1], &b16, &be)) {
                    a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                    b16 = narrow_materialize_ext(mod, fn, b, &out, b16, be, ln, lc);
                    PirInst cmp = pir_make_inst(copy.op, t16, ln, lc);
                    cmp.operand_count = 2u;
                    cmp.operands      = pir_alloc_ops(mod, 2u);
                    cmp.operands[0]   = a16;
                    cmp.operands[1]   = b16;
                    cmp.results[0]    = copy.results[0];
                    pir_fn_append_inst(fn, &out, cmp);
                    changed = true;
                    continue;
                }
            }

            /* Rule C2: Exact upper-bit-preserving i32 -> i16 narrowing. */
            if (narrow_is_sc(copy.ty, PIR_SCALAR_I32) && copy.results[0] != PIR_INVALID_ID) {
                /* and.i32(x, mask16) -> zext.i32(and.i16(trunc16(x), mask16)) */
                if (copy.op == PIR_OP_AND && copy.operand_count == 2u) {
                    uint64_t m = 0u;
                    bool m0 = narrow_const_u64(fn, def_inst, orig_nvals, copy.operands[0], &m) &&
                              (m & UINT64_C(0xFFFF0000)) == 0u;
                    bool m1 = !m0 && narrow_const_u64(fn, def_inst, orig_nvals, copy.operands[1], &m) &&
                              (m & UINT64_C(0xFFFF0000)) == 0u;
                    if (m0 || m1) {
                        PirOperand xop = m0 ? copy.operands[1] : copy.operands[0];
                        PirOperand x16 = narrow_materialize_trunc16(mod, fn, b, &out, def_inst,
                                                                    orig_nvals, xop, ln, lc);
                        PirInst an = pir_make_inst(PIR_OP_AND, t16, ln, lc);
                        an.operand_count = 2u;
                        an.operands      = pir_alloc_ops(mod, 2u);
                        an.operands[0]   = x16;
                        an.operands[1]   = pir_op_imm_i((uint16_t)(m & 0xFFFFu), false, t16);
                        an.results[0]    = pir_fn_new_val(mod, fn, "nw_a", t16, b, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &out, an);

                        PirInst zx = pir_make_inst(PIR_OP_ZEXT, copy.ty, ln, lc);
                        zx.operand_count = 1u;
                        zx.operands      = pir_alloc_ops(mod, 1u);
                        zx.operands[0]   = pir_op_val(an.results[0], t16);
                        zx.results[0]    = copy.results[0];
                        pir_fn_append_inst(fn, &out, zx);
                        changed = true;
                        continue;
                    }
                }
                /* and/or/xor.i32 of two zext16 or two sext16 */
                if ((copy.op == PIR_OP_AND || copy.op == PIR_OP_OR || copy.op == PIR_OP_XOR) &&
                    copy.operand_count == 2u) {
                    PirOperand a16, b16;
                    uint8_t ae = 0u, be = 0u;
                    bool mz = narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae) &&
                              narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[1], &b16, &be);
                    bool ms = !mz &&
                              narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae) &&
                              narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[1], &b16, &be);
                    if (mz || ms) {
                        a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                        b16 = narrow_materialize_ext(mod, fn, b, &out, b16, be, ln, lc);
                        PirInst bw = pir_make_inst(copy.op, t16, ln, lc);
                        bw.operand_count = 2u;
                        bw.operands      = pir_alloc_ops(mod, 2u);
                        bw.operands[0]   = a16;
                        bw.operands[1]   = b16;
                        bw.results[0]    = pir_fn_new_val(mod, fn, "nw_b", t16, b, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &out, bw);

                        PirInst ex = pir_make_inst(mz ? PIR_OP_ZEXT : PIR_OP_SEXT, copy.ty, ln, lc);
                        ex.operand_count = 1u;
                        ex.operands      = pir_alloc_ops(mod, 1u);
                        ex.operands[0]   = pir_op_val(bw.results[0], t16);
                        ex.results[0]    = copy.results[0];
                        pir_fn_append_inst(fn, &out, ex);
                        changed = true;
                        continue;
                    }
                }
                /* shr.i32(zext16(a), k) and sar.i32(sext16(a), k) for constant 0 <= k < 16 */
                if ((copy.op == PIR_OP_SHR || copy.op == PIR_OP_SAR) &&
                    copy.operand_count == 2u && (copy.flags & no_trap_mask) == 0u) {
                    uint64_t sh = 0u;
                    if (narrow_const_u64(fn, def_inst, orig_nvals, copy.operands[1], &sh) &&
                        (sh & 31u) < 16u && sh < 32u) {
                        PirOperand a16;
                        uint8_t ae = 0u;
                        bool ok = (copy.op == PIR_OP_SHR)
                                  ? narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae)
                                  : narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[0], &a16, &ae);
                        if (ok) {
                            a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                            PirInst si = pir_make_inst(copy.op, t16, ln, lc);
                            si.flags         = PIR_FLAG_MASK;
                            si.operand_count = 2u;
                            si.operands      = pir_alloc_ops(mod, 2u);
                            si.operands[0]   = a16;
                            si.operands[1]   = pir_op_imm_i((uint16_t)(sh & 15u), false, t16);
                            si.results[0]    = pir_fn_new_val(mod, fn, "nw_s", t16, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &out, si);

                            PirInst ex = pir_make_inst(copy.op == PIR_OP_SHR ? PIR_OP_ZEXT : PIR_OP_SEXT,
                                                       copy.ty, ln, lc);
                            ex.operand_count = 1u;
                            ex.operands      = pir_alloc_ops(mod, 1u);
                            ex.operands[0]   = pir_op_val(si.results[0], t16);
                            ex.results[0]    = copy.results[0];
                            pir_fn_append_inst(fn, &out, ex);
                            changed = true;
                            continue;
                        }
                    }
                }
                /* select.i32(c, zext16(a), zext16(b)) or sext16 */
                if (copy.op == PIR_OP_SELECT && copy.operand_count == 3u) {
                    PirOperand a16, b16;
                    uint8_t ae = 0u, be = 0u;
                    bool mz = narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[1], &a16, &ae) &&
                              narrow_match_zext16(fn, def_inst, orig_nvals, copy.operands[2], &b16, &be);
                    bool ms = !mz &&
                              narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[1], &a16, &ae) &&
                              narrow_match_sext16(fn, def_inst, orig_nvals, copy.operands[2], &b16, &be);
                    if (mz || ms) {
                        a16 = narrow_materialize_ext(mod, fn, b, &out, a16, ae, ln, lc);
                        b16 = narrow_materialize_ext(mod, fn, b, &out, b16, be, ln, lc);
                        PirInst sl = pir_make_inst(PIR_OP_SELECT, t16, ln, lc);
                        sl.operand_count = 3u;
                        sl.operands      = pir_alloc_ops(mod, 3u);
                        sl.operands[0]   = copy.operands[0];
                        sl.operands[1]   = a16;
                        sl.operands[2]   = b16;
                        sl.results[0]    = pir_fn_new_val(mod, fn, "nw_sl", t16, b, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &out, sl);

                        PirInst ex = pir_make_inst(mz ? PIR_OP_ZEXT : PIR_OP_SEXT, copy.ty, ln, lc);
                        ex.operand_count = 1u;
                        ex.operands      = pir_alloc_ops(mod, 1u);
                        ex.operands[0]   = pir_op_val(sl.results[0], t16);
                        ex.results[0]    = copy.results[0];
                        pir_fn_append_inst(fn, &out, ex);
                        changed = true;
                        continue;
                    }
                }
            }

            /* Rule C1: Demand-driven narrowing for i32/i64 ops whose ONLY uses are trunc.i16 / trunc.i8. */
            if ((narrow_is_sc(copy.ty, PIR_SCALAR_I32) || narrow_is_sc(copy.ty, PIR_SCALAR_I64)) &&
                copy.results[0] < orig_nvals &&
                use_cnt[copy.results[0]] > 0u && !non_trunc_use[copy.results[0]] &&
                (copy.flags & no_trap_mask) == 0u && copy.operand_count == 2u) {
                bool can_narrow_bin = (copy.op == PIR_OP_ADD || copy.op == PIR_OP_SUB ||
                                       copy.op == PIR_OP_MUL || copy.op == PIR_OP_AND ||
                                       copy.op == PIR_OP_OR  || copy.op == PIR_OP_XOR);
                uint64_t sh = 0u;
                bool can_narrow_shl = (copy.op == PIR_OP_SHL &&
                                       narrow_const_u64(fn, def_inst, orig_nvals, copy.operands[1], &sh) &&
                                       sh < 16u);
                if (can_narrow_bin || can_narrow_shl) {
                    PirOperand a16 = narrow_materialize_trunc16(mod, fn, b, &out, def_inst, orig_nvals,
                                                                copy.operands[0], ln, lc);
                    PirOperand b16 = can_narrow_shl
                                     ? pir_op_imm_i((uint16_t)sh, false, t16)
                                     : narrow_materialize_trunc16(mod, fn, b, &out, def_inst, orig_nvals,
                                                                  copy.operands[1], ln, lc);
                    PirInst ni = pir_make_inst(copy.op, t16, ln, lc);
                    if (copy.op == PIR_OP_ADD || copy.op == PIR_OP_SUB || copy.op == PIR_OP_MUL) {
                        ni.flags = PIR_FLAG_WRAP;
                    } else if (copy.op == PIR_OP_SHL) {
                        ni.flags = PIR_FLAG_MASK;
                    }
                    ni.operand_count = 2u;
                    ni.operands      = pir_alloc_ops(mod, 2u);
                    ni.operands[0]   = a16;
                    ni.operands[1]   = b16;
                    ni.results[0]    = pir_fn_new_val(mod, fn, "nw_o", t16, b, PIR_INVALID_ID, 0u);
                    pir_fn_append_inst(fn, &out, ni);

                    PirInst zx = pir_make_inst(PIR_OP_ZEXT, copy.ty, ln, lc);
                    zx.operand_count = 1u;
                    zx.operands      = pir_alloc_ops(mod, 1u);
                    zx.operands[0]   = pir_op_val(ni.results[0], t16);
                    zx.results[0]    = copy.results[0];
                    pir_fn_append_inst(fn, &out, zx);
                    changed = true;
                    continue;
                }
            }

            PIR_VEC_PUSH(&out, iid);
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = out;
    }

    if (has_alias) {
        pir_fn_apply_val_alias(fn, alias, orig_nvals);
    }

    free(alias);
    free(non_trunc_use);
    free(use_cnt);
    free(def_inst);
    return changed;
}

void pir_opt_narrow_i32_to_i16(PirModule *mod, const PirTargetSpec *target) {
    if (!mod || !target || target->caps.max_int_bits == 0u || target->caps.max_int_bits > 16u) {
        return;
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;
        for (uint32_t iter = 0u; iter < 4u; ++iter) {
            if (!narrow_i32_to_i16_func(mod, fn, target)) break;
        }
    }
}
