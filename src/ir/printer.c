/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "ir/printer.h"
#include "lower/lower.h"
#include "target/target.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool is_bare_sym(const char *s) {
    if (!s || !s[0]) return false;
    if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z') || s[0] == '_')) {
        return false;
    }
    for (size_t i = 1u; s[i]; ++i) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

static void print_escaped_string(const uint8_t *bytes, size_t len, FILE *out) {
    fputc('"', out);
    for (size_t i = 0u; i < len; ++i) {
        uint8_t b = bytes[i];
        switch (b) {
            case '\n': fputs("\\n", out);  break;
            case '\r': fputs("\\r", out);  break;
            case '\t': fputs("\\t", out);  break;
            case '\\': fputs("\\\\", out); break;
            case '"':  fputs("\\\"", out); break;
            case '\0': fputs("\\0", out);  break;
            default:
                if (b >= 0x20u && b <= 0x7Eu) {
                    fputc((int)b, out);
                } else {
                    fprintf(out, "\\x%02x", (unsigned)b);
                }
                break;
        }
    }
    fputc('"', out);
}

static void print_global_sym(const char *name, FILE *out) {
    if (pir_sym_is_raw(name)) {
        fputs("@raw", out);
        print_escaped_string((const uint8_t *)(name + 1), strlen(name + 1), out);
        return;
    }
    fputc('@', out);
    if (is_bare_sym(name)) {
        fputs(name, out);
    } else {
        print_escaped_string((const uint8_t *)name, strlen(name), out);
    }
}

static void print_u128(uint64_t hi, uint64_t lo, bool neg, FILE *out) {
    if (neg) fputc('-', out);
    if (hi == 0u) {
        fprintf(out, "%" PRIu64, lo);
    } else {
        fprintf(out, "0x%" PRIx64 "%016" PRIx64, hi, lo);
    }
}

static bool print_float_bits(uint64_t bits, PirType ty, FILE *out) {
    PirScalarType sc = (ty.kind == PIR_TYPE_VECTOR)
                       ? pir_vec_elem_scalar(ty.u.vec)
                       : (ty.kind == PIR_TYPE_SCALAR ? ty.u.scalar : PIR_SCALAR_F64);
    if (sc == PIR_SCALAR_F16) {
        fprintf(out, "f16:0x%04" PRIx16, (uint16_t)(bits & 0xFFFFu));
        return true;
    }
    double val = 0.0;
    if (sc == PIR_SCALAR_F32) {
        uint32_t b32 = (uint32_t)bits;
        float f = 0.0f;
        memcpy(&f, &b32, sizeof(f));
        val = (double)f;
    } else {
        memcpy(&val, &bits, sizeof(val));
    }

    if (isnan(val)) {
        if (sc == PIR_SCALAR_F32) {
            uint32_t b32 = (uint32_t)bits;
            if (b32 == 0x7fc00000u) { fputs("nan", out); return false; }
            if (b32 == 0xffc00000u) { fputs("-nan", out); return false; }
            fprintf(out, "f32:0x%08" PRIx32, b32);
            return true;
        }
        if (bits == UINT64_C(0x7ff8000000000000)) { fputs("nan", out); return false; }
        if (bits == UINT64_C(0xfff8000000000000)) { fputs("-nan", out); return false; }
        fprintf(out, "f64:0x%016" PRIx64, bits);
        return true;
    }
    if (isinf(val)) {
        fputs(val < 0.0 ? "-inf" : "inf", out);
        return false;
    }
    char buf[64];
    if (sc == PIR_SCALAR_F32) {
        snprintf(buf, sizeof(buf), "%.9g", val);
    } else {
        snprintf(buf, sizeof(buf), "%.17g", val);
    }
    fputs(buf, out);
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
        fputs(".0", out);
    }
    return false;
}

static const char *scalar_name(PirScalarType s) {
    switch (s) {
        case PIR_SCALAR_VOID:   return "void";
        case PIR_SCALAR_I8:     return "i8";
        case PIR_SCALAR_I16:    return "i16";
        case PIR_SCALAR_I32:    return "i32";
        case PIR_SCALAR_I64:    return "i64";
        case PIR_SCALAR_I128:   return "i128";
        case PIR_SCALAR_IPTR:   return "iptr";
        case PIR_SCALAR_F16:    return "f16";
        case PIR_SCALAR_F32:    return "f32";
        case PIR_SCALAR_F64:    return "f64";
        case PIR_SCALAR_PTR:    return "ptr";
        case PIR_SCALAR_VALIST: return "va_list";
    }
    return "void";
}

static const char *vec_name(PirVecType v) {
    switch (v) {
        case PIR_VEC_NONE:   return "none";
        case PIR_VEC_V8I8:   return "v8i8";
        case PIR_VEC_V4I16:  return "v4i16";
        case PIR_VEC_V2I32:  return "v2i32";
        case PIR_VEC_V2F32:  return "v2f32";
        case PIR_VEC_V16I8:  return "v16i8";
        case PIR_VEC_V8I16:  return "v8i16";
        case PIR_VEC_V4I32:  return "v4i32";
        case PIR_VEC_V2I64:  return "v2i64";
        case PIR_VEC_V4F32:  return "v4f32";
        case PIR_VEC_V2F64:  return "v2f64";
        case PIR_VEC_V32I8:  return "v32i8";
        case PIR_VEC_V16I16: return "v16i16";
        case PIR_VEC_V8I32:  return "v8i32";
        case PIR_VEC_V4I64:  return "v4i64";
        case PIR_VEC_V8F32:  return "v8f32";
        case PIR_VEC_V4F64:  return "v4f64";
        case PIR_VEC_V64I8:  return "v64i8";
        case PIR_VEC_V32I16: return "v32i16";
        case PIR_VEC_V16I32: return "v16i32";
        case PIR_VEC_V8I64:  return "v8i64";
        case PIR_VEC_V16F32: return "v16f32";
        case PIR_VEC_V8F64:  return "v8f64";
    }
    return "none";
}

void pir_print_type(const PirModule *mod, PirType ty, FILE *out) {
    switch (ty.kind) {
        case PIR_TYPE_SCALAR:
            fputs(scalar_name(ty.u.scalar), out);
            if (ty.u.scalar == PIR_SCALAR_PTR && ty.addrspace != 0u) {
                fprintf(out, "(%u)", (unsigned)ty.addrspace);
            }
            break;
        case PIR_TYPE_VECTOR:
            fputs(vec_name(ty.u.vec), out);
            break;
        case PIR_TYPE_NAMED_AGG: {
            if (ty.u.agg_id >= mod->agg_types.len) {
                fputs("@<invalid>", out);
                break;
            }
            const PirAggDef *agg = &mod->agg_types.data[ty.u.agg_id];
            if (agg->name) {
                print_global_sym(agg->name, out);
            } else {
                fprintf(out, "array(%" PRIu64 ", ", agg->array_len);
                pir_print_type(mod, agg->elem_type, out);
                fputc(')', out);
            }
            break;
        }
    }
}

static const char *order_name(PirMemOrder o) {
    switch (o) {
        case PIR_ORDER_NONE:    return "none";
        case PIR_ORDER_RELAXED: return "relaxed";
        case PIR_ORDER_ACQUIRE: return "acquire";
        case PIR_ORDER_RELEASE: return "release";
        case PIR_ORDER_ACQ_REL: return "acq_rel";
        case PIR_ORDER_SEQ_CST: return "seq_cst";
    }
    return "none";
}

static const char *rmw_name(PirRmwOp r) {
    switch (r) {
        case PIR_RMW_ADD:   return "add";
        case PIR_RMW_SUB:   return "sub";
        case PIR_RMW_AND:   return "and";
        case PIR_RMW_OR:    return "or";
        case PIR_RMW_XOR:   return "xor";
        case PIR_RMW_XCHG:  return "xchg";
        case PIR_RMW_NAND:  return "nand";
        case PIR_RMW_MIN_S: return "min_s";
        case PIR_RMW_MIN_U: return "min_u";
        case PIR_RMW_MAX_S: return "max_s";
        case PIR_RMW_MAX_U: return "max_u";
    }
    return "add";
}

static const char *opcode_name(PirOpcode op) {
    switch (op) {
        case PIR_OP_CONST:             return "const";
        case PIR_OP_COPY:              return "copy";
        case PIR_OP_ADDR:              return "addr";
        case PIR_OP_ADD:               return "add";
        case PIR_OP_SUB:               return "sub";
        case PIR_OP_MUL:               return "mul";
        case PIR_OP_DIV_S:             return "div_s";
        case PIR_OP_DIV_U:             return "div_u";
        case PIR_OP_REM_S:             return "rem_s";
        case PIR_OP_REM_U:             return "rem_u";
        case PIR_OP_NEG:               return "neg";
        case PIR_OP_NOT:               return "not";
        case PIR_OP_ABS:               return "abs";
        case PIR_OP_MIN_S:             return "min_s";
        case PIR_OP_MIN_U:             return "min_u";
        case PIR_OP_MAX_S:             return "max_s";
        case PIR_OP_MAX_U:             return "max_u";
        case PIR_OP_ADD_SAT_S:         return "add_sat_s";
        case PIR_OP_ADD_SAT_U:         return "add_sat_u";
        case PIR_OP_SUB_SAT_S:         return "sub_sat_s";
        case PIR_OP_SUB_SAT_U:         return "sub_sat_u";
        case PIR_OP_ADD_OVF_S:         return "add_ovf_s";
        case PIR_OP_ADD_OVF_U:         return "add_ovf_u";
        case PIR_OP_SUB_OVF_S:         return "sub_ovf_s";
        case PIR_OP_SUB_OVF_U:         return "sub_ovf_u";
        case PIR_OP_MUL_OVF_S:         return "mul_ovf_s";
        case PIR_OP_MUL_OVF_U:         return "mul_ovf_u";
        case PIR_OP_MUL_WIDE_U:        return "mul_wide_u";
        case PIR_OP_MUL_WIDE_S:        return "mul_wide_s";
        case PIR_OP_ADD_CARRY:         return "add_carry";
        case PIR_OP_SUB_BORROW:        return "sub_borrow";
        case PIR_OP_AND:               return "and";
        case PIR_OP_OR:                return "or";
        case PIR_OP_XOR:               return "xor";
        case PIR_OP_SHL:               return "shl";
        case PIR_OP_SHR:               return "shr";
        case PIR_OP_SAR:               return "sar";
        case PIR_OP_ROTL:              return "rotl";
        case PIR_OP_ROTR:              return "rotr";
        case PIR_OP_CLZ:               return "clz";
        case PIR_OP_CTZ:               return "ctz";
        case PIR_OP_POPCNT:            return "popcnt";
        case PIR_OP_BSWAP:             return "bswap";
        case PIR_OP_BITREV:            return "bitrev";
        case PIR_OP_FADD:              return "fadd";
        case PIR_OP_FSUB:              return "fsub";
        case PIR_OP_FMUL:              return "fmul";
        case PIR_OP_FDIV:              return "fdiv";
        case PIR_OP_FNEG:              return "fneg";
        case PIR_OP_FABS:              return "fabs";
        case PIR_OP_FMIN:              return "fmin";
        case PIR_OP_FMAX:              return "fmax";
        case PIR_OP_FSQRT:             return "fsqrt";
        case PIR_OP_FMA:               return "fma";
        case PIR_OP_FLOOR:             return "floor";
        case PIR_OP_CEIL:              return "ceil";
        case PIR_OP_FTRUNC:            return "ftrunc";
        case PIR_OP_ROUND:             return "round";
        case PIR_OP_CMP_EQ:            return "cmp_eq";
        case PIR_OP_CMP_NE:            return "cmp_ne";
        case PIR_OP_CMP_LT_S:          return "cmp_lt_s";
        case PIR_OP_CMP_LT_U:          return "cmp_lt_u";
        case PIR_OP_CMP_LE_S:          return "cmp_le_s";
        case PIR_OP_CMP_LE_U:          return "cmp_le_u";
        case PIR_OP_CMP_GT_S:          return "cmp_gt_s";
        case PIR_OP_CMP_GT_U:          return "cmp_gt_u";
        case PIR_OP_CMP_GE_S:          return "cmp_ge_s";
        case PIR_OP_CMP_GE_U:          return "cmp_ge_u";
        case PIR_OP_FCMP_OEQ:          return "fcmp_oeq";
        case PIR_OP_FCMP_ONE:          return "fcmp_one";
        case PIR_OP_FCMP_OLT:          return "fcmp_olt";
        case PIR_OP_FCMP_OLE:          return "fcmp_ole";
        case PIR_OP_FCMP_OGT:          return "fcmp_ogt";
        case PIR_OP_FCMP_OGE:          return "fcmp_oge";
        case PIR_OP_FCMP_UEQ:          return "fcmp_ueq";
        case PIR_OP_FCMP_UNE:          return "fcmp_une";
        case PIR_OP_FCMP_ULT:          return "fcmp_ult";
        case PIR_OP_FCMP_ULE:          return "fcmp_ule";
        case PIR_OP_FCMP_UGT:          return "fcmp_ugt";
        case PIR_OP_FCMP_UGE:          return "fcmp_uge";
        case PIR_OP_SELECT:            return "select";
        case PIR_OP_ZEXT:              return "zext";
        case PIR_OP_SEXT:              return "sext";
        case PIR_OP_TRUNC:             return "trunc";
        case PIR_OP_ICVT_S:            return "icvt_s";
        case PIR_OP_ICVT_U:            return "icvt_u";
        case PIR_OP_FPTOSI:            return "fptosi";
        case PIR_OP_FPTOUI:            return "fptoui";
        case PIR_OP_SITOFP:            return "sitofp";
        case PIR_OP_UITOFP:            return "uitofp";
        case PIR_OP_FPEXT:             return "fpext";
        case PIR_OP_FPTRUNC:           return "fptrunc";
        case PIR_OP_BITCAST:           return "bitcast";
        case PIR_OP_PTRTOINT:          return "ptrtoint";
        case PIR_OP_INTTOPTR:          return "inttoptr";
        case PIR_OP_ADDRSPACECAST:     return "addrspacecast";
        case PIR_OP_SPLAT:             return "splat";
        case PIR_OP_EXTRACT:           return "extract";
        case PIR_OP_INSERT:            return "insert";
        case PIR_OP_SHUFFLE:           return "shuffle";
        case PIR_OP_ALLOCA:            return "alloca";
        case PIR_OP_ALLOCA_PTR:        return "alloca.ptr";
        case PIR_OP_ALLOCA_DYN:        return "alloca_dyn";
        case PIR_OP_STACKSAVE:         return "stacksave";
        case PIR_OP_STACKRESTORE:      return "stackrestore";
        case PIR_OP_FIELD_PTR:         return "field_ptr";
        case PIR_OP_ELEM_PTR:          return "elem_ptr";
        case PIR_OP_PTR_ADD:           return "ptr_add";
        case PIR_OP_LOAD:              return "load";
        case PIR_OP_STORE:             return "store";
        case PIR_OP_MEMCPY:            return "memcpy";
        case PIR_OP_MEMMOVE:           return "memmove";
        case PIR_OP_MEMSET:            return "memset";
        case PIR_OP_ATOMIC_LOAD:       return "atomic_load";
        case PIR_OP_ATOMIC_STORE:      return "atomic_store";
        case PIR_OP_ATOMIC_RMW:        return "atomic_rmw";
        case PIR_OP_ATOMIC_CMPXCHG:    return "atomic_cmpxchg";
        case PIR_OP_FENCE:             return "fence";
        case PIR_OP_VA_START:          return "va_start";
        case PIR_OP_VA_ARG:            return "va_arg";
        case PIR_OP_VA_ARG_BUF:        return "va_arg_buf";
        case PIR_OP_VA_COPY:           return "va_copy";
        case PIR_OP_VA_END:            return "va_end";
        case PIR_OP_CALL:              return "call";
        case PIR_OP_CALL_INDIRECT:     return "call_indirect";
        case PIR_OP_TRAP_IF:           return "trap_if";
        case PIR_OP_DBG_DECLARE:       return ".dbg_declare";
        case PIR_OP_DBG_VALUE:         return ".dbg_value";
        case PIR_OP_JMP:               return "jmp";
        case PIR_OP_BR:                return "br";
        case PIR_OP_SWITCH:            return "switch";
        case PIR_OP_INVOKE:            return "invoke";
        case PIR_OP_INVOKE_INDIRECT:   return "invoke_indirect";
        case PIR_OP_RESUME:            return "resume";
        case PIR_OP_RET:               return "ret";
        case PIR_OP_TAILCALL:          return "tailcall";
        case PIR_OP_TAILCALL_INDIRECT: return "tailcall_indirect";
        case PIR_OP_TRAP:              return "trap";
        case PIR_OP_UNREACHABLE:       return "unreachable";
    }
    return "unknown";
}

static void print_flags(uint32_t flags, FILE *out) {
    if (flags == PIR_FLAG_NONE) return;
    static const struct { uint32_t bit; const char *name; } tbl[] = {
        { PIR_FLAG_WRAP,     "wrap"     },
        { PIR_FLAG_TRAP,     "trap"     },
        { PIR_FLAG_TRAP_S,   "trap_s"   },
        { PIR_FLAG_TRAP_U,   "trap_u"   },
        { PIR_FLAG_UNSAFE,   "unsafe"   },
        { PIR_FLAG_UNSAFE_S, "unsafe_s" },
        { PIR_FLAG_UNSAFE_U, "unsafe_u" },
        { PIR_FLAG_FAST,     "fast"     },
        { PIR_FLAG_INBOUNDS, "inbounds" },
        { PIR_FLAG_VOLATILE, "volatile" },
        { PIR_FLAG_NOUNWIND, "nounwind" },
        { PIR_FLAG_NONZERO,  "nonzero"  }
    };
    fputs(" [", out);
    bool first = true;
    for (size_t i = 0u; i < sizeof(tbl) / sizeof(tbl[0]); ++i) {
        if (flags & tbl[i].bit) {
            if (!first) fputs(", ", out);
            fputs(tbl[i].name, out);
            first = false;
        }
    }
    fputc(']', out);
}

static void print_operand_ex(const PirModule *mod, const PirFunction *fn,
                             const PirOperand *op, bool allow_colon_type, FILE *out) {
    bool self_typed_bits = false;
    switch (op->kind) {
        case PIR_OPER_VAL:
            if (op->u.val < fn->values.len) {
                fprintf(out, "%%%s", fn->values.data[op->u.val].name);
            } else {
                fprintf(out, "%%<invalid:%u>", op->u.val);
            }
            break;
        case PIR_OPER_IMM_INT:
            print_u128(op->u.imm_int.hi, op->u.imm_int.lo, op->u.imm_int.is_negative, out);
            break;
        case PIR_OPER_IMM_FLOAT:
            self_typed_bits = print_float_bits(op->u.imm_float.bits, op->type, out);
            break;
        case PIR_OPER_SYM:
            print_global_sym(op->u.sym.name, out);
            if (op->u.sym.offset > 0)      fprintf(out, " + %" PRId64, op->u.sym.offset);
            else if (op->u.sym.offset < 0) fprintf(out, " - %" PRIu64, UINT64_C(0) - (uint64_t)op->u.sym.offset);
            break;
        case PIR_OPER_INVOKE_RET:
            if (op->u.invoke_ret.has_index) {
                fprintf(out, "ret.%u", op->u.invoke_ret.index);
            } else {
                fputs("ret", out);
            }
            break;
        case PIR_OPER_INVOKE_EXN:
            fputs("exn", out);
            break;
        case PIR_OPER_UNDEF:
            fputs("undef", out);
            if (op->has_explicit_type && op->call_abi != PIR_PARAM_BYVAL &&
                op->type.kind != PIR_TYPE_NAMED_AGG &&
                !(op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID)) {
                fputc('.', out);
                pir_print_type(mod, op->type, out);
                self_typed_bits = true;
            }
            break;
    }
    if (allow_colon_type && op->has_explicit_type && !self_typed_bits) {
        fputs(": ", out);
        if (op->call_abi == PIR_PARAM_BYVAL) {
            fputs("byval(", out);
            pir_print_type(mod, op->call_abi_type, out);
            fputc(')', out);
        } else {
            pir_print_type(mod, op->type, out);
        }
    } else if (allow_colon_type && !self_typed_bits &&
               (op->call_attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u &&
               op->call_abi != PIR_PARAM_BYVAL &&
               !(op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID)) {
        fputs(": ", out);
        pir_print_type(mod, op->type, out);
    }
    if (op->call_attrs & PIR_PATTR_SIGNEXT) {
        fputs(" signext", out);
    }
    if (op->call_attrs & PIR_PATTR_ZEROEXT) {
        fputs(" zeroext", out);
    }
    if (op->call_byval_size > 0u) {
        fprintf(out, " byval_size %" PRIu64, op->call_byval_size);
    }
    if (op->call_byval_align > 0u) {
        fprintf(out, " byval_align %u", op->call_byval_align);
    }
    if (op->call_stack_align > 0u) {
        fprintf(out, " stack_align %u", op->call_stack_align);
    }
    if (op->call_force_stack) {
        fputs(" force_stack", out);
    }
    if (op->call_group_words > 0u) {
        fprintf(out, " group_words %u", (unsigned)op->call_group_words);
    }
}

static void print_operand(const PirModule *mod, const PirFunction *fn,
                          const PirOperand *op, FILE *out) {
    print_operand_ex(mod, fn, op, false, out);
}

static void print_operand_tagged(const PirModule *mod, const PirFunction *fn,
                                 const PirOperand *op, FILE *out) {
    print_operand_ex(mod, fn, op, true, out);
}

static void print_branch_target(const PirModule *mod, const PirFunction *fn,
                                const PirBranchTarget *bt, FILE *out) {
    if (bt->target < fn->blocks.len) {
        fputs(fn->blocks.data[bt->target].label, out);
    } else {
        fprintf(out, "<invalid:%u>", bt->target);
    }
    if (bt->arg_count > 0u) {
        fputc('(', out);
        for (uint32_t i = 0u; i < bt->arg_count; ++i) {
            if (i > 0u) fputs(", ", out);
            print_operand(mod, fn, &bt->args[i], out);
        }
        fputc(')', out);
    }
}

static void print_param_list(const PirModule *mod, const PirParamDecl *params,
                             uint32_t count, bool is_variadic, FILE *out) {
    fputc('(', out);
    for (uint32_t i = 0u; i < count; ++i) {
        if (i > 0u) fputs(", ", out);
        if (params[i].name) {
            fprintf(out, "%%%s: ", params[i].name);
        }
        switch (params[i].abi_kind) {
            case PIR_PARAM_NORMAL:
                pir_print_type(mod, params[i].type, out);
                break;
            case PIR_PARAM_BYVAL:
                fputs("byval(", out);
                pir_print_type(mod, params[i].abi_type, out);
                fputc(')', out);
                break;
            case PIR_PARAM_RETBUF:
                fputs("retbuf(", out);
                pir_print_type(mod, params[i].abi_type, out);
                fputc(')', out);
                break;
        }
        if (params[i].attrs & PIR_PATTR_NOALIAS)  fputs(" noalias", out);
        if (params[i].attrs & PIR_PATTR_SIGNEXT)  fputs(" signext", out);
        if (params[i].attrs & PIR_PATTR_ZEROEXT)  fputs(" zeroext", out);
        if (params[i].abi_byval_size > 0u) {
            fprintf(out, " byval_size %" PRIu64, params[i].abi_byval_size);
        }
        if (params[i].abi_byval_align > 0u) {
            fprintf(out, " byval_align %u", params[i].abi_byval_align);
        }
        if (params[i].abi_stack_align > 0u) {
            fprintf(out, " stack_align %u", params[i].abi_stack_align);
        }
        if (params[i].abi_force_stack) {
            fputs(" force_stack", out);
        }
        if (params[i].abi_group_words > 0u) {
            fprintf(out, " group_words %u", (unsigned)params[i].abi_group_words);
        }
    }
    if (is_variadic) {
        if (count > 0u) fputs(", ", out);
        fputs("...", out);
    }
    fputc(')', out);
}

static void print_linkage(PirLinkage l, bool is_weak_extern, FILE *out) {
    switch (l) {
        case PIR_LINK_INTERNAL: break;
        case PIR_LINK_EXPORT:   fputs("export ", out); break;
        case PIR_LINK_HIDDEN:   fputs("hidden ", out); break;
        case PIR_LINK_EXTERN:
            fputs(is_weak_extern ? "weak extern " : "extern ", out);
            break;
        case PIR_LINK_WEAK:     fputs("weak ", out); break;
    }
}

static void print_ret_types(const PirModule *mod, PirType ret_type,
                            const PirType *ret_types, uint32_t ret_count, FILE *out) {
    if (ret_count >= 2u && ret_types) {
        fputc('(', out);
        for (uint32_t i = 0u; i < ret_count; ++i) {
            if (i > 0u) fputs(", ", out);
            pir_print_type(mod, ret_types[i], out);
        }
        fputc(')', out);
    } else {
        pir_print_type(mod, ret_type, out);
    }
}

static void print_proc_attrs(PirCallingConv cc, uint32_t attrs,
                             const char *sec, const PirCabiRetInfo *cabi_ret, FILE *out) {
    switch (cc) {
        case PIR_CC_INTERNAL: break;
        case PIR_CC_C:        fputs(", cc \"c\"", out); break;
    }
    if (sec) {
        fputs(", section ", out);
        print_escaped_string((const uint8_t *)sec, strlen(sec), out);
    }
    static const struct { uint32_t bit; const char *text; } ATTR_STRS[] = {
        { PIR_FATTR_NOUNWIND,      ", nounwind"      },
        { PIR_FATTR_NORETURN,      ", noreturn"      },
        { PIR_FATTR_READONLY,      ", readonly"      },
        { PIR_FATTR_INLINE,        ", inline"        },
        { PIR_FATTR_NOINLINE,      ", noinline"      },
        { PIR_FATTR_NAKED,         ", naked"         },
        { PIR_FATTR_RETURNS_TWICE, ", returns_twice" },
        { PIR_FATTR_RET_SIGNEXT,   ", signext"       },
        { PIR_FATTR_RET_ZEROEXT,   ", zeroext"       }
    };
    for (size_t i = 0u; i < sizeof(ATTR_STRS) / sizeof(ATTR_STRS[0]); ++i) {
        if (attrs & ATTR_STRS[i].bit) fputs(ATTR_STRS[i].text, out);
    }
    if (cabi_ret) {
        switch (cabi_ret->kind) {
            case PIR_CABI_RET_NONE:
                break;
            case PIR_CABI_RET_SRET_X8:
                fputs(", sret_x8", out);
                break;
            case PIR_CABI_RET_SRET_RAX:
                fputs(", sret_rax", out);
                break;
        }
    }
}

/* =========================================================================
 * Global Data Item Directives & Aggregate Walker
 * ========================================================================= */

typedef enum {
    DATA_DIR_NONE = 0,
    DATA_DIR_BYTES,
    DATA_DIR_I8,
    DATA_DIR_I16,
    DATA_DIR_I32,
    DATA_DIR_I64,
    DATA_DIR_I128,
    DATA_DIR_IPTR,
    DATA_DIR_F16,
    DATA_DIR_F32,
    DATA_DIR_F64,
    DATA_DIR_PTR,
    DATA_DIR_REL32,
    DATA_DIR_ZERO
} DataDirKind;

static const char *data_dir_name(DataDirKind k) {
    switch (k) {
        case DATA_DIR_BYTES: return ".bytes";
        case DATA_DIR_I8:    return ".i8";
        case DATA_DIR_I16:   return ".i16";
        case DATA_DIR_I32:   return ".i32";
        case DATA_DIR_I64:   return ".i64";
        case DATA_DIR_I128:  return ".i128";
        case DATA_DIR_IPTR:  return ".iptr";
        case DATA_DIR_F16:   return ".f16";
        case DATA_DIR_F32:   return ".f32";
        case DATA_DIR_F64:   return ".f64";
        case DATA_DIR_PTR:   return ".ptr";
        case DATA_DIR_REL32: return ".rel32";
        case DATA_DIR_ZERO:  return ".zero";
        case DATA_DIR_NONE:  return "";
    }
    return "";
}

static DataDirKind scalar_to_data_dir(PirScalarType sc) {
    switch (sc) {
        case PIR_SCALAR_I8:   return DATA_DIR_I8;
        case PIR_SCALAR_I16:  return DATA_DIR_I16;
        case PIR_SCALAR_I32:  return DATA_DIR_I32;
        case PIR_SCALAR_I64:  return DATA_DIR_I64;
        case PIR_SCALAR_I128: return DATA_DIR_I128;
        case PIR_SCALAR_IPTR: return DATA_DIR_IPTR;
        case PIR_SCALAR_F16:  return DATA_DIR_F16;
        case PIR_SCALAR_F32:  return DATA_DIR_F32;
        case PIR_SCALAR_F64:  return DATA_DIR_F64;
        case PIR_SCALAR_PTR:  return DATA_DIR_PTR;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_VALIST:
            return DATA_DIR_BYTES;
    }
    return DATA_DIR_BYTES;
}

typedef struct {
    FILE       *out;
    DataDirKind cur_dir;
    uint32_t    cur_count;
} DataEmitCtx;

static void data_emit_flush(DataEmitCtx *dc) {
    if (dc->cur_dir != DATA_DIR_NONE) {
        fputc('\n', dc->out);
        dc->cur_dir   = DATA_DIR_NONE;
        dc->cur_count = 0u;
    }
}

static bool data_dir_coalescable(DataDirKind k) {
    return k == DATA_DIR_BYTES ||
           k == DATA_DIR_I8 || k == DATA_DIR_I16 || k == DATA_DIR_I32 ||
           k == DATA_DIR_I64 || k == DATA_DIR_I128 || k == DATA_DIR_IPTR ||
           k == DATA_DIR_F16 || k == DATA_DIR_F32 || k == DATA_DIR_F64;
}

static void data_emit_item(DataEmitCtx *dc, const PirGlobalItem *it,
                           PirType hint_ty, bool has_type) {
    PirScalarType hint_sc = PIR_SCALAR_VOID;
    if (has_type) {
        if (hint_ty.kind == PIR_TYPE_SCALAR) {
            hint_sc = hint_ty.u.scalar;
        } else if (hint_ty.kind == PIR_TYPE_VECTOR) {
            hint_sc = pir_vec_elem_scalar(hint_ty.u.vec);
        }
    }
    PirScalarType eff_sc = (it->item_scalar != PIR_SCALAR_VOID) ? it->item_scalar : hint_sc;

    DataDirKind dk = DATA_DIR_BYTES;
    switch (it->kind) {
        case PIR_GITEM_BYTES: dk = DATA_DIR_BYTES; break;
        case PIR_GITEM_ZERO:  dk = DATA_DIR_ZERO;  break;
        case PIR_GITEM_RELOC: dk = DATA_DIR_PTR;   break;
        case PIR_GITEM_REL32: dk = DATA_DIR_REL32; break;
        case PIR_GITEM_INT:
            dk = (eff_sc == PIR_SCALAR_VOID) ? DATA_DIR_BYTES : scalar_to_data_dir(eff_sc);
            break;
        case PIR_GITEM_FLOAT: {
            PirScalarType fsc = pir_scalar_is_float(eff_sc) ? eff_sc : PIR_SCALAR_F64;
            dk = scalar_to_data_dir(fsc);
            break;
        }
    }

    if (dk == DATA_DIR_ZERO) {
        data_emit_flush(dc);
        if (it->len > 0u) {
            fprintf(dc->out, "    .zero %" PRIu64 "\n", it->len);
        } else {
            fputs("    .zero\n", dc->out);
        }
        return;
    }

    bool can_append = (dc->cur_dir == dk && data_dir_coalescable(dk) && dc->cur_count < 8u);
    if (can_append) {
        fputs(", ", dc->out);
        dc->cur_count++;
    } else {
        data_emit_flush(dc);
        fprintf(dc->out, "    %s ", data_dir_name(dk));
        dc->cur_dir   = dk;
        dc->cur_count = 1u;
    }

    switch (it->kind) {
        case PIR_GITEM_BYTES:
            print_escaped_string(it->bytes, (size_t)it->len, dc->out);
            break;
        case PIR_GITEM_ZERO:
            break;
        case PIR_GITEM_INT:
            if (dk == DATA_DIR_PTR) {
                if (it->int_lo == 0u && it->int_hi == 0u && !it->int_neg) {
                    fputs("null", dc->out);
                } else {
                    print_u128(it->int_hi, it->int_lo, it->int_neg, dc->out);
                }
            } else if (dk == DATA_DIR_F16 || dk == DATA_DIR_F32 || dk == DATA_DIR_F64) {
                double dv = (double)it->int_lo;
                if (it->int_neg) dv = -dv;
                uint64_t fbits = 0u;
                PirScalarType fsc = (dk == DATA_DIR_F16) ? PIR_SCALAR_F16
                                  : (dk == DATA_DIR_F32) ? PIR_SCALAR_F32 : PIR_SCALAR_F64;
                if (fsc == PIR_SCALAR_F16) {
                    uint64_t b64 = 0u;
                    memcpy(&b64, &dv, sizeof(b64));
                    fbits = (uint64_t)pir_f64_to_f16_bits(b64);
                } else if (fsc == PIR_SCALAR_F32) {
                    float fv = (float)dv;
                    uint32_t b32 = 0u;
                    memcpy(&b32, &fv, sizeof(b32));
                    fbits = (uint64_t)b32;
                } else {
                    memcpy(&fbits, &dv, sizeof(fbits));
                }
                print_float_bits(fbits, pir_type_scalar(fsc), dc->out);
            } else {
                print_u128(it->int_hi, it->int_lo, it->int_neg, dc->out);
            }
            break;
        case PIR_GITEM_FLOAT: {
            PirScalarType fsc = pir_scalar_is_float(eff_sc) ? eff_sc : PIR_SCALAR_F64;
            uint64_t fbits = (fsc == PIR_SCALAR_F32 && it->has_f32_bits)
                             ? (uint64_t)it->float32_bits
                             : it->float_bits;
            print_float_bits(fbits, pir_type_scalar(fsc), dc->out);
            break;
        }
        case PIR_GITEM_RELOC:
            print_global_sym(it->sym_name, dc->out);
            if (it->sym_offset > 0)      fprintf(dc->out, " + %" PRId64, it->sym_offset);
            else if (it->sym_offset < 0) fprintf(dc->out, " - %" PRIu64, UINT64_C(0) - (uint64_t)it->sym_offset);
            break;
        case PIR_GITEM_REL32:
            print_global_sym(it->sym_name, dc->out);
            if (it->sym_offset > 0)      fprintf(dc->out, " + %" PRId64, it->sym_offset);
            else if (it->sym_offset < 0) fprintf(dc->out, " - %" PRIu64, UINT64_C(0) - (uint64_t)it->sym_offset);
            fputs(" - ", dc->out);
            print_global_sym(it->rel_base, dc->out);
            break;
    }

    if (!data_dir_coalescable(dk)) {
        data_emit_flush(dc);
    }
}

static void print_agg_on_zero(PirType ty, const PirGlobalItem *it, uint64_t byte_size, void *ctx) {
    (void)byte_size;
    data_emit_item((DataEmitCtx *)ctx, it, ty, true);
}

static void print_agg_on_scalar(PirScalarType sc, const PirGlobalItem *it, uint64_t byte_size, void *ctx) {
    (void)byte_size;
    data_emit_item((DataEmitCtx *)ctx, it, pir_type_scalar(sc), true);
}

static void print_agg_on_i8_string(uint64_t array_len, uint64_t byte_size,
                                   const PirGlobalItem *it, void *ctx) {
    (void)array_len;
    (void)byte_size;
    data_emit_item((DataEmitCtx *)ctx, it, pir_type_scalar(PIR_SCALAR_I8), true);
}

static void print_agg_on_union_reloc(const PirGlobalItem *it, void *ctx) {
    data_emit_item((DataEmitCtx *)ctx, it, pir_type_scalar(PIR_SCALAR_PTR), true);
}

/* =========================================================================
 * Instructions
 * ========================================================================= */

static void print_inst(const PirModule *mod, const PirFunction *fn,
                       const PirInst *inst, FILE *out) {
    fputs("    ", out);
    uint32_t rc = pir_inst_result_count(inst);
    if (rc > 0u && pir_inst_result(inst, 0u) != PIR_INVALID_ID) {
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(inst, r);
            if (rv == PIR_INVALID_ID) break;
            if (r > 0u) fputs(", ", out);
            fprintf(out, "%%%s", fn->values.data[rv].name);
        }
        fputs(" = ", out);
    }

    fputs(opcode_name(inst->op), out);

    /* Print opcode sub-op / type suffix where syntactically expected. */
    switch (inst->op) {
        case PIR_OP_ATOMIC_RMW:
            fprintf(out, ".%s.", rmw_name(inst->rmw_op));
            pir_print_type(mod, inst->ty, out);
            break;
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
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_PTR_ADD:
        case PIR_OP_LOAD: case PIR_OP_STORE:
        case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_STORE: case PIR_OP_ATOMIC_CMPXCHG:
        case PIR_OP_VA_ARG:
        case PIR_OP_SWITCH:
            fputc('.', out);
            pir_print_type(mod, inst->ty, out);
            break;
        case PIR_OP_ADDR:
        case PIR_OP_ALLOCA: case PIR_OP_ALLOCA_PTR: case PIR_OP_ALLOCA_DYN:
        case PIR_OP_STACKSAVE: case PIR_OP_STACKRESTORE:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_FENCE:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_CALL: case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TRAP_IF:
        case PIR_OP_DBG_DECLARE: case PIR_OP_DBG_VALUE:
        case PIR_OP_JMP: case PIR_OP_BR:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
        case PIR_OP_RET: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_TRAP: case PIR_OP_UNREACHABLE:
            break;
    }

    /* Print instruction-specific operands & metadata. */
    switch (inst->op) {
        case PIR_OP_ALLOCA:
            fputc(' ', out);
            pir_print_type(mod, inst->aux_type, out);
            if (inst->align > 0u) fprintf(out, ", align %u", inst->align);
            break;
        case PIR_OP_ALLOCA_PTR:
            fprintf(out, " %" PRIu64 ", align %u", inst->imm_u64, inst->align);
            break;
        case PIR_OP_ALLOCA_DYN: {
            fputc(' ', out);
            const PirOperand *op = &inst->operands[0];
            if (!op->has_explicit_type &&
                (op->kind == PIR_OPER_IMM_INT || op->kind == PIR_OPER_IMM_FLOAT ||
                 op->kind == PIR_OPER_UNDEF) &&
                !(op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) &&
                !(op->type.kind == PIR_TYPE_VECTOR && op->type.u.vec == PIR_VEC_NONE)) {
                PirOperand op_copy = *op;
                op_copy.has_explicit_type = true;
                print_operand_tagged(mod, fn, &op_copy, out);
            } else {
                print_operand_tagged(mod, fn, op, out);
            }
            fprintf(out, ", align %u", inst->align);
            break;
        }
        case PIR_OP_FIELD_PTR:
            fputc(' ', out);
            pir_print_type(mod, inst->aux_type, out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[0], out);
            fprintf(out, ", %" PRIu64, inst->imm_u64);
            break;
        case PIR_OP_ELEM_PTR:
            fputc(' ', out);
            pir_print_type(mod, inst->aux_type, out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            break;
        case PIR_OP_LOAD:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fprintf(out, ", align %u", inst->align);
            print_flags(inst->flags, out);
            break;
        case PIR_OP_STORE:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fprintf(out, ", align %u", inst->align);
            print_flags(inst->flags, out);
            break;
        case PIR_OP_MEMCPY:
        case PIR_OP_MEMMOVE:
        case PIR_OP_MEMSET:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[2], out);
            fprintf(out, ", align %u", inst->align);
            print_flags(inst->flags, out);
            break;
        case PIR_OP_ATOMIC_LOAD:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fprintf(out, " [%s]", order_name(inst->order));
            break;
        case PIR_OP_ATOMIC_STORE:
        case PIR_OP_ATOMIC_RMW:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fprintf(out, " [%s]", order_name(inst->order));
            break;
        case PIR_OP_ATOMIC_CMPXCHG:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[2], out);
            fprintf(out, " [%s, %s]", order_name(inst->order), order_name(inst->fail_order));
            break;
        case PIR_OP_FENCE:
            fprintf(out, " [%s]", order_name(inst->order));
            break;
        case PIR_OP_VA_ARG_BUF:
            fputc(' ', out);
            pir_print_type(mod, inst->aux_type, out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            break;
        case PIR_OP_EXTRACT:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fprintf(out, ", %" PRIu64, inst->imm_u64);
            break;
        case PIR_OP_INSERT:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fprintf(out, ", %" PRIu64, inst->imm_u64);
            break;
        case PIR_OP_SHUFFLE:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fputs(" [", out);
            if (inst->shuffle_mask) {
                for (uint32_t k = 0u; k < inst->shuffle_len; ++k) {
                    if (k > 0u) fputs(", ", out);
                    fprintf(out, "%u", (unsigned)inst->shuffle_mask[k]);
                }
            }
            fputc(']', out);
            break;
        case PIR_OP_CALL:
        case PIR_OP_TAILCALL:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            if (inst->sig_id != PIR_INVALID_ID && inst->sig_id < mod->sigs.len) {
                fputs(" : ", out);
                print_global_sym(mod->sigs.data[inst->sig_id].name, out);
            }
            fputc('(', out);
            for (uint32_t k = 1u; k < inst->operand_count; ++k) {
                if (k > 1u) fputs(", ", out);
                print_operand_tagged(mod, fn, &inst->operands[k], out);
            }
            fputc(')', out);
            print_flags(inst->flags, out);
            break;
        case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TAILCALL_INDIRECT:
            fputc(' ', out);
            if (inst->sig_id < mod->sigs.len) {
                print_global_sym(mod->sigs.data[inst->sig_id].name, out);
            } else {
                fputs("@<invalid_sig>", out);
            }
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputc('(', out);
            for (uint32_t k = 1u; k < inst->operand_count; ++k) {
                if (k > 1u) fputs(", ", out);
                print_operand_tagged(mod, fn, &inst->operands[k], out);
            }
            fputc(')', out);
            print_flags(inst->flags, out);
            break;
        case PIR_OP_TRAP_IF:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            break;
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            fprintf(out, " !%s, ",
                    inst->dbg_var < mod->dbg_recs.len ? mod->dbg_recs.data[inst->dbg_var].id_name : "?");
            if (inst->operand_count >= 1u) {
                print_operand_ex(mod, fn, &inst->operands[0], inst->op == PIR_OP_DBG_VALUE, out);
            }
            for (uint32_t k = 0u; k < inst->dbg_expr_count; ++k) {
                const PirDbgExprOp *eo = &inst->dbg_expr[k];
                switch (eo->kind) {
                    case PIR_DBG_EXPR_DEREF:
                        fputs(", deref", out);
                        break;
                    case PIR_DBG_EXPR_PLUS_CONST:
                        fprintf(out, ", plus_const %" PRId64, eo->imm);
                        break;
                    case PIR_DBG_EXPR_PIECE:
                        fprintf(out, ", piece %" PRId64 ", %u", eo->imm, eo->bits);
                        break;
                }
            }
            break;
        case PIR_OP_INVOKE:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            if (inst->sig_id != PIR_INVALID_ID && inst->sig_id < mod->sigs.len) {
                fputs(" : ", out);
                print_global_sym(mod->sigs.data[inst->sig_id].name, out);
            }
            fputc('(', out);
            for (uint32_t k = 1u; k < inst->operand_count; ++k) {
                if (k > 1u) fputs(", ", out);
                print_operand_tagged(mod, fn, &inst->operands[k], out);
            }
            fputs("), then ", out);
            print_branch_target(mod, fn, &inst->targets[0], out);
            fputs(", unwind ", out);
            print_branch_target(mod, fn, &inst->targets[1], out);
            break;
        case PIR_OP_INVOKE_INDIRECT:
            fputc(' ', out);
            if (inst->sig_id < mod->sigs.len) {
                print_global_sym(mod->sigs.data[inst->sig_id].name, out);
            } else {
                fputs("@<invalid_sig>", out);
            }
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputc('(', out);
            for (uint32_t k = 1u; k < inst->operand_count; ++k) {
                if (k > 1u) fputs(", ", out);
                print_operand_tagged(mod, fn, &inst->operands[k], out);
            }
            fputs("), then ", out);
            print_branch_target(mod, fn, &inst->targets[0], out);
            fputs(", unwind ", out);
            print_branch_target(mod, fn, &inst->targets[1], out);
            break;
        case PIR_OP_JMP:
            fputc(' ', out);
            print_branch_target(mod, fn, &inst->targets[0], out);
            break;
        case PIR_OP_BR:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_branch_target(mod, fn, &inst->targets[0], out);
            fputs(", ", out);
            print_branch_target(mod, fn, &inst->targets[1], out);
            break;
        case PIR_OP_SWITCH:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_branch_target(mod, fn, &inst->targets[0], out);
            fputc('\n', out);
            for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                const PirSwitchCase *sc = &inst->switch_cases[c];
                if (sc->is_range) {
                    const char *rdir = sc->is_signed_range ? ".range_s" : ".range_u";
                    fprintf(out, "        %s ", rdir);
                    print_u128(sc->lo_hi, sc->lo_lo, sc->lo_neg, out);
                    fputs(", ", out);
                    print_u128(sc->hi_hi, sc->hi_lo, sc->hi_neg, out);
                    fputs(", ", out);
                    print_branch_target(mod, fn, &sc->target, out);
                } else {
                    fputs("        .case ", out);
                    print_u128(sc->lo_hi, sc->lo_lo, sc->lo_neg, out);
                    fputs(", ", out);
                    print_branch_target(mod, fn, &sc->target, out);
                }
                fputc('\n', out);
            }
            fputs("    .endswitch", out);
            break;
        case PIR_OP_RET:
            if (inst->operand_count > 0u) {
                fputc(' ', out);
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (k > 0u) fputs(", ", out);
                    print_operand(mod, fn, &inst->operands[k], out);
                }
            }
            break;
        case PIR_OP_STACKSAVE:
        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            break;
        case PIR_OP_CONST: case PIR_OP_COPY: case PIR_OP_ADDR:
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
        case PIR_OP_STACKRESTORE:
        case PIR_OP_PTR_ADD:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_RESUME: {
            bool is_cast = pir_op_is_cast(inst->op);
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                fputs(k == 0u ? " " : ", ", out);
                const PirOperand *op = &inst->operands[k];
                bool force_ty = false;
                if (is_cast && !op->has_explicit_type &&
                    !(op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_VOID) &&
                    !(op->type.kind == PIR_TYPE_VECTOR && op->type.u.vec == PIR_VEC_NONE) &&
                    (op->kind == PIR_OPER_IMM_INT || op->kind == PIR_OPER_IMM_FLOAT ||
                     op->kind == PIR_OPER_UNDEF)) {
                    force_ty = true;
                }
                if (force_ty) {
                    PirOperand op_copy = *op;
                    op_copy.has_explicit_type = true;
                    print_operand_tagged(mod, fn, &op_copy, out);
                } else {
                    print_operand_ex(mod, fn, op, is_cast, out);
                }
            }
            print_flags(inst->flags, out);
            break;
        }
    }
    fputc('\n', out);
}

/* =========================================================================
 * Debug Metadata Records (.dbg_* ... .enddbg)
 * ========================================================================= */

static const char *dbg_id_name(const PirModule *mod, PirDbgId id) {
    return (id < mod->dbg_recs.len) ? mod->dbg_recs.data[id].id_name : "?";
}

static bool print_dbg_recs(const PirModule *mod, bool emitted_any, FILE *out) {
    bool has_live = false;
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        if (mod->dbg_recs.data[i].kind != PIR_DBG_NONE) { has_live = true; break; }
    }
    if (!has_live) return emitted_any;
    if (emitted_any) fputc('\n', out);
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        const PirDbgRec *r = &mod->dbg_recs.data[i];
        if (r->kind == PIR_DBG_NONE) continue;
        switch (r->kind) {
            case PIR_DBG_NONE:
                break;
            case PIR_DBG_CU:
                fprintf(out, ".dbg_cu !%s, producer=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.cu.producer ? r->u.cu.producer : ""),
                                     r->u.cu.producer ? strlen(r->u.cu.producer) : 0u, out);
                fputs(", lang=", out);
                print_escaped_string((const uint8_t *)(r->u.cu.lang ? r->u.cu.lang : ""),
                                     r->u.cu.lang ? strlen(r->u.cu.lang) : 0u, out);
                fputs(", dir=", out);
                print_escaped_string((const uint8_t *)(r->u.cu.dir ? r->u.cu.dir : ""),
                                     r->u.cu.dir ? strlen(r->u.cu.dir) : 0u, out);
                fprintf(out, ", opt=%u\n", r->u.cu.opt);
                break;
            case PIR_DBG_NAMESPACE:
                fprintf(out, ".dbg_namespace !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.ns.name ? r->u.ns.name : ""),
                                     r->u.ns.name ? strlen(r->u.ns.name) : 0u, out);
                fprintf(out, ", parent=!%s, file=%u, line=%u\n",
                        dbg_id_name(mod, r->u.ns.parent), r->u.ns.file, r->u.ns.line);
                break;
            case PIR_DBG_FUNC:
                fprintf(out, ".dbg_proc !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.func.name ? r->u.func.name : ""),
                                     r->u.func.name ? strlen(r->u.func.name) : 0u, out);
                if (r->u.func.link) {
                    fputs(", link=", out);
                    print_escaped_string((const uint8_t *)r->u.func.link, strlen(r->u.func.link), out);
                }
                fprintf(out, ", file=%u, line=%u, type=!%s, scope=!%s\n",
                        r->u.func.file, r->u.func.line,
                        dbg_id_name(mod, r->u.func.type_id),
                        dbg_id_name(mod, r->u.func.scope));
                break;
            case PIR_DBG_SCOPE:
                fprintf(out, ".dbg_scope !%s, parent=!%s, file=%u, line=%u, col=%u\n",
                        r->id_name, dbg_id_name(mod, r->u.scope.parent),
                        r->u.scope.file, r->u.scope.line, r->u.scope.col);
                break;
            case PIR_DBG_LOC:
                fprintf(out, ".dbg_loc !%s, file=%u, line=%u, col=%u, scope=!%s",
                        r->id_name, r->u.loc.file, r->u.loc.line, r->u.loc.col,
                        dbg_id_name(mod, r->u.loc.scope));
                if (r->u.loc.inlined_at != PIR_INVALID_ID && r->u.loc.inlined_at < mod->dbg_recs.len) {
                    fprintf(out, ", inlined_at=!%s", mod->dbg_recs.data[r->u.loc.inlined_at].id_name);
                }
                fputc('\n', out);
                break;
            case PIR_DBG_BASE: {
                static const char *const encs[] = { "signed", "unsigned", "float", "bool", "char", "utf", "address" };
                fprintf(out, ".dbg_base !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.base.name ? r->u.base.name : ""),
                                     r->u.base.name ? strlen(r->u.base.name) : 0u, out);
                fprintf(out, ", bits=%u, enc=%s\n", r->u.base.bits, encs[r->u.base.enc]);
                break;
            }
            case PIR_DBG_DERIVED: {
                static const char *const dks[] = { "ptr", "ref", "const", "volatile", "restrict", "typedef" };
                fprintf(out, ".dbg_derived !%s, kind=%s, base=", r->id_name, dks[r->u.derived.dkind]);
                if (r->u.derived.base == PIR_INVALID_ID) {
                    fputs("void", out);
                } else {
                    fprintf(out, "!%s", dbg_id_name(mod, r->u.derived.base));
                }
                if (r->u.derived.name) {
                    fputs(", name=", out);
                    print_escaped_string((const uint8_t *)r->u.derived.name, strlen(r->u.derived.name), out);
                }
                if (r->u.derived.bits > 0u) fprintf(out, ", bits=%u", r->u.derived.bits);
                fputc('\n', out);
                break;
            }
            case PIR_DBG_ARRAY:
                fprintf(out, ".dbg_array !%s, elem=!%s", r->id_name, dbg_id_name(mod, r->u.array.elem));
                if (r->u.array.has_len)   fprintf(out, ", len=%" PRIu64, r->u.array.len);
                if (r->u.array.has_lower) fprintf(out, ", lower=%" PRId64, r->u.array.lower);
                fputc('\n', out);
                break;
            case PIR_DBG_COMPOSITE: {
                static const char *const cks[] = { "struct", "union", "class", "tuple" };
                fprintf(out, ".dbg_composite !%s, kind=%s, name=", r->id_name, cks[r->u.composite.ckind]);
                print_escaped_string((const uint8_t *)(r->u.composite.name ? r->u.composite.name : ""),
                                     r->u.composite.name ? strlen(r->u.composite.name) : 0u, out);
                fprintf(out, ", bytes=%" PRIu64 ", align=%u, file=%u, line=%u\n",
                        r->u.composite.bytes, r->u.composite.align,
                        r->u.composite.file, r->u.composite.line);
                for (uint32_t m = 0u; m < r->u.composite.member_count; ++m) {
                    const PirDbgMember *mb = &r->u.composite.members[m];
                    fputs("    .dbg_member name=", out);
                    print_escaped_string((const uint8_t *)(mb->name ? mb->name : ""),
                                         mb->name ? strlen(mb->name) : 0u, out);
                    fprintf(out, ", type=!%s, offset=%" PRIu64,
                            dbg_id_name(mod, mb->type_id), mb->offset);
                    if (mb->has_bitfield) {
                        fprintf(out, ", bit_offset=%u, bit_size=%u", mb->bit_offset, mb->bit_size);
                    }
                    fputc('\n', out);
                }
                fputs(".enddbg\n", out);
                break;
            }
            case PIR_DBG_ENUM:
                fprintf(out, ".dbg_enum !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.en.name ? r->u.en.name : ""),
                                     r->u.en.name ? strlen(r->u.en.name) : 0u, out);
                fprintf(out, ", base=!%s, bytes=%" PRIu64 ", file=%u, line=%u\n",
                        dbg_id_name(mod, r->u.en.base), r->u.en.bytes,
                        r->u.en.file, r->u.en.line);
                for (uint32_t v = 0u; v < r->u.en.variant_count; ++v) {
                    const PirDbgVariant *vr = &r->u.en.variants[v];
                    fputs("    .dbg_variant name=", out);
                    print_escaped_string((const uint8_t *)(vr->name ? vr->name : ""),
                                         vr->name ? strlen(vr->name) : 0u, out);
                    if (vr->is_tagged) {
                        fprintf(out, ", disc=%" PRId64 ", type=!%s, offset=%" PRIu64 "\n",
                                vr->value, dbg_id_name(mod, vr->type_id), vr->offset);
                    } else {
                        fprintf(out, ", value=%" PRId64 "\n", vr->value);
                    }
                }
                fputs(".enddbg\n", out);
                break;
            case PIR_DBG_SUBRANGE:
                fprintf(out, ".dbg_subrange !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.subrange.name ? r->u.subrange.name : ""),
                                     r->u.subrange.name ? strlen(r->u.subrange.name) : 0u, out);
                fprintf(out, ", base=!%s, lo=%" PRId64 ", hi=%" PRId64 "\n",
                        dbg_id_name(mod, r->u.subrange.base),
                        r->u.subrange.lo, r->u.subrange.hi);
                break;
            case PIR_DBG_FUNC_TYPE:
                fprintf(out, ".dbg_proc_type !%s, ret=", r->id_name);
                if (r->u.func_type.ret == PIR_INVALID_ID) {
                    fputs("void", out);
                } else {
                    fprintf(out, "!%s", dbg_id_name(mod, r->u.func_type.ret));
                }
                fputs(", params=(", out);
                for (uint32_t p = 0u; p < r->u.func_type.param_count; ++p) {
                    fprintf(out, "%s!%s", p > 0u ? ", " : "",
                            dbg_id_name(mod, r->u.func_type.params[p]));
                }
                fputs(")\n", out);
                break;
            case PIR_DBG_GLOBAL:
                fprintf(out, ".dbg_global !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.global.name ? r->u.global.name : ""),
                                     r->u.global.name ? strlen(r->u.global.name) : 0u, out);
                fprintf(out, ", type=!%s, file=%u, line=%u, scope=!%s\n",
                        dbg_id_name(mod, r->u.global.type_id),
                        r->u.global.file, r->u.global.line,
                        dbg_id_name(mod, r->u.global.scope));
                break;
            case PIR_DBG_VAR:
                fprintf(out, ".dbg_var !%s, name=", r->id_name);
                print_escaped_string((const uint8_t *)(r->u.var.name ? r->u.var.name : ""),
                                     r->u.var.name ? strlen(r->u.var.name) : 0u, out);
                fprintf(out, ", type=!%s, file=%u, line=%u, scope=!%s",
                        dbg_id_name(mod, r->u.var.type_id),
                        r->u.var.file, r->u.var.line,
                        dbg_id_name(mod, r->u.var.scope));
                if (r->u.var.arg > 0u) fprintf(out, ", arg=%u", r->u.var.arg);
                fputc('\n', out);
                break;
        }
    }
    return true;
}

/* =========================================================================
 * Module Emission (Canonical PIR v1.0.0 Assembly-Styled Syntax)
 * ========================================================================= */

void pir_print_module(const PirModule *mod, FILE *out) {
    bool emitted_any = false;

    if (mod->target_triple) {
        fputs(".target ", out);
        print_escaped_string((const uint8_t *)mod->target_triple, strlen(mod->target_triple), out);
        fputc('\n', out);
        emitted_any = true;
    }

    for (uint32_t i = 0u; i < mod->files.len; ++i) {
        fprintf(out, ".file %u, ", mod->files.data[i].id);
        print_escaped_string((const uint8_t *)mod->files.data[i].path,
                             strlen(mod->files.data[i].path), out);
        fputc('\n', out);
        emitted_any = true;
    }

    /* Structural types (.type ... .endtype) */
    bool first_type = true;
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        const PirAggDef *a = &mod->agg_types.data[i];
        if (!a->name) continue;
        if (first_type && emitted_any) fputc('\n', out);
        first_type  = false;
        emitted_any = true;

        fputs(".type ", out);
        print_global_sym(a->name, out);
        switch (a->kind) {
            case PIR_AGG_ARRAY:
                fprintf(out, ", array, %" PRIu64 ", ", a->array_len);
                pir_print_type(mod, a->elem_type, out);
                if (a->min_align > 0u) fprintf(out, ", align %u", a->min_align);
                if (a->abi_memory) fputs(", memory", out);
                fputc('\n', out);
                break;
            case PIR_AGG_STRUCT:
            case PIR_AGG_PACKED_STRUCT:
            case PIR_AGG_UNION:
                if (a->kind == PIR_AGG_STRUCT)             fputs(", struct", out);
                else if (a->kind == PIR_AGG_PACKED_STRUCT) fputs(", packed", out);
                else                                       fputs(", union", out);
                if (a->min_align > 0u) fprintf(out, ", align %u", a->min_align);
                if (a->abi_memory) fputs(", memory", out);
                fputc('\n', out);
                for (uint32_t f = 0u; f < a->field_count; ++f) {
                    fputs("    .field ", out);
                    pir_print_type(mod, a->fields[f], out);
                    fputc('\n', out);
                }
                fputs(".endtype\n", out);
                break;
            case PIR_AGG_LAYOUT:
                fprintf(out, ", layout, size %" PRIu64 ", align %u",
                        a->explicit_size, a->min_align ? a->min_align : 1u);
                if (a->abi_memory) fputs(", memory", out);
                fputc('\n', out);
                for (uint32_t f = 0u; f < a->field_count; ++f) {
                    fprintf(out, "    .at %" PRIu64 ", ",
                            a->field_offsets ? a->field_offsets[f] : 0u);
                    pir_print_type(mod, a->fields[f], out);
                    fputc('\n', out);
                }
                fputs(".endtype\n", out);
                break;
        }
    }

    /* Procedure signatures (.sig) */
    if (mod->sigs.len > 0u) {
        if (emitted_any) fputc('\n', out);
        emitted_any = true;
        for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
            const PirSigDef *s = &mod->sigs.data[i];
            fputs(".sig ", out);
            print_global_sym(s->name, out);
            fputc(' ', out);
            print_param_list(mod, s->params, s->param_count, s->is_variadic, out);
            fputs(" : ", out);
            print_ret_types(mod, s->ret_type, s->ret_types, s->ret_count, out);
            print_proc_attrs(s->cc, s->attrs, NULL, &s->cabi_ret, out);
            fputc('\n', out);
        }
    }

    /* Debug metadata records (.dbg_* ... .enddbg) */
    emitted_any = print_dbg_recs(mod, emitted_any, out);

    /* Globals (.rodata / .data / .tls ... .enddata) */
    if (mod->globals.len > 0u) {
        if (emitted_any) fputc('\n', out);
        emitted_any = true;

        PirTargetSpec parsed_target;
        const PirTargetSpec *print_target = NULL;
        if (mod->target_triple && pir_target_from_triple(mod->target_triple, &parsed_target)) {
            print_target = &parsed_target;
        }
        int8_t stack_pad_cache[64];
        int8_t *pad_cache = NULL;
        if (mod->agg_types.len > 0u) {
            pad_cache = (mod->agg_types.len <= 64u)
                        ? stack_pad_cache
                        : (int8_t *)malloc(mod->agg_types.len);
            if (!pad_cache) abort();
            memset(pad_cache, -1, mod->agg_types.len);
        }

        for (uint32_t i = 0u; i < mod->globals.len; ++i) {
            const PirGlobal *g = &mod->globals.data[i];
            switch (g->seg) {
                case PIR_GSEG_RODATA: fputs(".rodata ", out); break;
                case PIR_GSEG_DATA:   fputs(".data ", out);   break;
                case PIR_GSEG_TLS:    fputs(".tls ", out);    break;
            }
            print_linkage(g->linkage, g->is_weak_extern, out);
            print_global_sym(g->name, out);
            if (g->has_type) {
                fputs(", ", out);
                pir_print_type(mod, g->type, out);
            }
            if (g->addrspace != 0u) {
                fprintf(out, ", addrspace %u", (unsigned)g->addrspace);
            }
            if (g->section) {
                fputs(", section ", out);
                print_escaped_string((const uint8_t *)g->section, strlen(g->section), out);
            }
            if (g->align > 0u) {
                fprintf(out, ", align %u", g->align);
            }
            if (g->dbg_id != PIR_INVALID_ID && g->dbg_id < mod->dbg_recs.len) {
                fprintf(out, ", !dbg !%s", mod->dbg_recs.data[g->dbg_id].id_name);
            }
            fputc('\n', out);

            /* External declarations (extern / weak extern) omit body and .enddata. */
            if (g->linkage == PIR_LINK_EXTERN) {
                continue;
            }

            if (g->is_zeroinit) {
                if (g->has_type) {
                    fputs("    .zero\n", out);
                } else if (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO &&
                           g->items[0].len > 0u) {
                    fprintf(out, "    .zero %" PRIu64 "\n", g->items[0].len);
                } else if (g->flat_size > 0u) {
                    fprintf(out, "    .zero %" PRIu64 "\n", g->flat_size);
                } else {
                    fputs("    .zero\n", out);
                }
            } else if (g->item_count > 0u) {
                DataEmitCtx dc = { out, DATA_DIR_NONE, 0u };
                if (g->has_type && g->type.kind == PIR_TYPE_NAMED_AGG) {
                    PirAggInitVisitor vis = {
                        false,
                        NULL,
                        NULL,
                        print_agg_on_zero,
                        print_agg_on_scalar,
                        print_agg_on_i8_string,
                        print_agg_on_union_reloc
                    };
                    uint32_t idx = pir_agg_init_walk(mod, print_target, g->type,
                                                     g->items, g->item_count,
                                                     pad_cache, &vis, &dc);
                    while (idx < g->item_count) {
                        data_emit_item(&dc, &g->items[idx++], g->type, true);
                    }
                } else {
                    PirType hint = g->has_type ? g->type : pir_type_scalar(PIR_SCALAR_VOID);
                    for (uint32_t k = 0u; k < g->item_count; ++k) {
                        data_emit_item(&dc, &g->items[k], hint, g->has_type);
                    }
                }
                data_emit_flush(&dc);
            }
            fputs(".enddata\n", out);
        }

        if (pad_cache && pad_cache != stack_pad_cache) free(pad_cache);
    }

    /* Symbol aliases (.alias) */
    if (mod->aliases.len > 0u) {
        if (emitted_any) fputc('\n', out);
        emitted_any = true;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            const PirAlias *al = &mod->aliases.data[i];
            fputs(".alias ", out);
            print_linkage(al->linkage, false, out);
            print_global_sym(al->name, out);
            fputs(", ", out);
            print_global_sym(al->target, out);
            fputc('\n', out);
        }
    }

    /* Module-level raw assembly (.asm) */
    if (mod->module_asms.len > 0u) {
        if (emitted_any) fputc('\n', out);
        emitted_any = true;
        for (uint32_t i = 0u; i < mod->module_asms.len; ++i) {
            fputs(".asm ", out);
            print_escaped_string((const uint8_t *)mod->module_asms.data[i],
                                 strlen(mod->module_asms.data[i]), out);
            fputc('\n', out);
        }
    }

    /* Procedures (.proc ... .endproc) */
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *fn = &mod->funcs.data[i];
        if (emitted_any) fputc('\n', out);
        emitted_any = true;

        fputs(".proc ", out);
        print_linkage(fn->linkage, fn->is_weak_extern, out);
        print_global_sym(fn->name, out);
        fputc(' ', out);
        print_param_list(mod, fn->params, fn->param_count, fn->is_variadic, out);
        fputs(" : ", out);
        print_ret_types(mod, fn->ret_type, fn->ret_types, fn->ret_count, out);
        print_proc_attrs(fn->cc, fn->attrs, fn->section, &fn->cabi_ret, out);
        if (fn->dbg_id != PIR_INVALID_ID && fn->dbg_id < mod->dbg_recs.len) {
            fprintf(out, ", !dbg !%s", mod->dbg_recs.data[fn->dbg_id].id_name);
        }
        fputc('\n', out);

        if (!fn->is_defined) {
            continue;
        }
        if (fn->naked_asm != NULL) {
            fputs("    .asm ", out);
            print_escaped_string((const uint8_t *)fn->naked_asm, strlen(fn->naked_asm), out);
            fputs("\n.endproc\n", out);
            continue;
        }
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            fputs(blk->label, out);
            if (blk->params.len > 0u) {
                fputs(" (", out);
                for (uint32_t k = 0u; k < blk->params.len; ++k) {
                    if (k > 0u) fputs(", ", out);
                    const PirValueDef *vd = &fn->values.data[blk->params.data[k]];
                    fprintf(out, "%%%s: ", vd->name);
                    pir_print_type(mod, vd->type, out);
                }
                fputc(')', out);
            }
            fputs(":\n", out);
            uint32_t last_loc = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *inst = &fn->insts.data[blk->insts.data[j]];
                if (inst->loc_idx != 0u && inst->loc_idx != last_loc) {
                    const PirSourceLoc *loc = &fn->locs.data[inst->loc_idx];
                    fprintf(out, "    .loc %u, %u, %u", loc->file_id, loc->line, loc->col);
                    if (loc->scope_id != PIR_INVALID_ID && loc->scope_id < mod->dbg_recs.len) {
                        fprintf(out, ", scope !%s", mod->dbg_recs.data[loc->scope_id].id_name);
                    }
                    if (loc->inlined_at != PIR_INVALID_ID && loc->inlined_at < mod->dbg_recs.len) {
                        fprintf(out, ", inlined_at !%s", mod->dbg_recs.data[loc->inlined_at].id_name);
                    }
                    fputc('\n', out);
                    last_loc = inst->loc_idx;
                }
                print_inst(mod, fn, inst, out);
            }
        }
        fputs(".endproc\n", out);
    }
}
