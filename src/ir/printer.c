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

static void print_escaped_cstr(const char *s, FILE *out) {
    if (!s) s = "";
    print_escaped_string((const uint8_t *)s, strlen(s), out);
}

static void print_global_sym(const char *name, FILE *out) {
    if (pir_sym_is_raw(name)) {
        fputs("@raw", out);
        print_escaped_cstr(name + 1, out);
        return;
    }
    fputc('@', out);
    if (is_bare_sym(name)) {
        fputs(name, out);
    } else {
        print_escaped_cstr(name, out);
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

static void pir_print_type(const PirModule *mod, PirType ty, FILE *out) {
    switch (ty.kind) {
        case PIR_TYPE_SCALAR:
            fputs(pir_scalar_type_name(ty.u.scalar), out);
            if (ty.u.scalar == PIR_SCALAR_PTR && ty.addrspace != 0u) {
                fprintf(out, "(%u)", (unsigned)ty.addrspace);
            }
            break;
        case PIR_TYPE_VECTOR:
            fputs(pir_vec_type_name(ty.u.vec), out);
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

/* =========================================================================
 * Authoritative Declarative Vector, Opcode & Enum Metadata Tables
 * ========================================================================= */

const PirVecInfo PIR_VEC_INFO[PIR_VEC_COUNT] = {
    [PIR_VEC_NONE]   = { "none",   PIR_SCALAR_VOID,  0u,   0u, PIR_VEC_NONE   },
    [PIR_VEC_V8I8]   = { "v8i8",   PIR_SCALAR_I8,    8u,  64u, PIR_VEC_V8I8   },
    [PIR_VEC_V4I16]  = { "v4i16",  PIR_SCALAR_I16,   4u,  64u, PIR_VEC_V4I16  },
    [PIR_VEC_V2I32]  = { "v2i32",  PIR_SCALAR_I32,   2u,  64u, PIR_VEC_V2I32  },
    [PIR_VEC_V2F32]  = { "v2f32",  PIR_SCALAR_F32,   2u,  64u, PIR_VEC_V2I32  },
    [PIR_VEC_V16I8]  = { "v16i8",  PIR_SCALAR_I8,   16u, 128u, PIR_VEC_V16I8  },
    [PIR_VEC_V8I16]  = { "v8i16",  PIR_SCALAR_I16,   8u, 128u, PIR_VEC_V8I16  },
    [PIR_VEC_V4I32]  = { "v4i32",  PIR_SCALAR_I32,   4u, 128u, PIR_VEC_V4I32  },
    [PIR_VEC_V2I64]  = { "v2i64",  PIR_SCALAR_I64,   2u, 128u, PIR_VEC_V2I64  },
    [PIR_VEC_V4F32]  = { "v4f32",  PIR_SCALAR_F32,   4u, 128u, PIR_VEC_V4I32  },
    [PIR_VEC_V2F64]  = { "v2f64",  PIR_SCALAR_F64,   2u, 128u, PIR_VEC_V2I64  },
    [PIR_VEC_V32I8]  = { "v32i8",  PIR_SCALAR_I8,   32u, 256u, PIR_VEC_V32I8  },
    [PIR_VEC_V16I16] = { "v16i16", PIR_SCALAR_I16,  16u, 256u, PIR_VEC_V16I16 },
    [PIR_VEC_V8I32]  = { "v8i32",  PIR_SCALAR_I32,   8u, 256u, PIR_VEC_V8I32  },
    [PIR_VEC_V4I64]  = { "v4i64",  PIR_SCALAR_I64,   4u, 256u, PIR_VEC_V4I64  },
    [PIR_VEC_V8F32]  = { "v8f32",  PIR_SCALAR_F32,   8u, 256u, PIR_VEC_V8I32  },
    [PIR_VEC_V4F64]  = { "v4f64",  PIR_SCALAR_F64,   4u, 256u, PIR_VEC_V4I64  },
    [PIR_VEC_V64I8]  = { "v64i8",  PIR_SCALAR_I8,   64u, 512u, PIR_VEC_V64I8  },
    [PIR_VEC_V32I16] = { "v32i16", PIR_SCALAR_I16,  32u, 512u, PIR_VEC_V32I16 },
    [PIR_VEC_V16I32] = { "v16i32", PIR_SCALAR_I32,  16u, 512u, PIR_VEC_V16I32 },
    [PIR_VEC_V8I64]  = { "v8i64",  PIR_SCALAR_I64,   8u, 512u, PIR_VEC_V8I64  },
    [PIR_VEC_V16F32] = { "v16f32", PIR_SCALAR_F32,  16u, 512u, PIR_VEC_V16I32 },
    [PIR_VEC_V8F64]  = { "v8f64",  PIR_SCALAR_F64,   8u, 512u, PIR_VEC_V8I64  }
};

const char *const PIR_MEM_ORDER_NAMES[PIR_MEM_ORDER_COUNT] = {
    [PIR_ORDER_NONE]    = "none",
    [PIR_ORDER_RELAXED] = "relaxed",
    [PIR_ORDER_ACQUIRE] = "acquire",
    [PIR_ORDER_RELEASE] = "release",
    [PIR_ORDER_ACQ_REL] = "acq_rel",
    [PIR_ORDER_SEQ_CST] = "seq_cst"
};

const char *const PIR_RMW_OP_NAMES[PIR_RMW_OP_COUNT] = {
    [PIR_RMW_ADD]   = "add",
    [PIR_RMW_SUB]   = "sub",
    [PIR_RMW_AND]   = "and",
    [PIR_RMW_OR]    = "or",
    [PIR_RMW_XOR]   = "xor",
    [PIR_RMW_XCHG]  = "xchg",
    [PIR_RMW_NAND]  = "nand",
    [PIR_RMW_MIN_S] = "min_s",
    [PIR_RMW_MIN_U] = "min_u",
    [PIR_RMW_MAX_S] = "max_s",
    [PIR_RMW_MAX_U] = "max_u"
};

const PirFlagName PIR_SEM_FLAG_NAMES[PIR_SEM_FLAG_COUNT] = {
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
    { "nonzero",  PIR_FLAG_NONZERO  },
    { "contract", PIR_FLAG_CONTRACT }
};

const PirFlagName PIR_FUNC_ATTR_NAMES[PIR_FUNC_ATTR_COUNT] = {
    { "nounwind",      PIR_FATTR_NOUNWIND      },
    { "noreturn",      PIR_FATTR_NORETURN      },
    { "readonly",      PIR_FATTR_READONLY      },
    { "inline",        PIR_FATTR_INLINE        },
    { "always_inline", PIR_FATTR_ALWAYS_INLINE },
    { "noinline",      PIR_FATTR_NOINLINE      },
    { "naked",         PIR_FATTR_NAKED         },
    { "returns_twice", PIR_FATTR_RETURNS_TWICE },
    { "signext",       PIR_FATTR_RET_SIGNEXT   },
    { "zeroext",       PIR_FATTR_RET_ZEROEXT   }
};

#define OP_TY   ((uint8_t)PIR_OP_PROP_HAS_TYPE_SUFFIX)
#define OP_TERM ((uint8_t)PIR_OP_PROP_IS_TERMINATOR)
#define OP_CAST ((uint8_t)(PIR_OP_PROP_HAS_TYPE_SUFFIX | PIR_OP_PROP_IS_CAST))
#define F_ARITH ((uint16_t)(PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U))
#define F_SDIV  ((uint16_t)(PIR_FLAG_WRAP | PIR_FLAG_UNSAFE))
#define F_SHFT  ((uint16_t)(PIR_FLAG_TRAP | PIR_FLAG_UNSAFE))
#define F_FPCON ((uint16_t)(PIR_FLAG_FAST | PIR_FLAG_CONTRACT))

const PirOpInfo PIR_OP_INFO[PIR_OP_COUNT] = {
    [PIR_OP_CONST]             = { "const",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_COPY]              = { "copy",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ADDR]              = { "addr",              PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_ADD]               = { "add",               PIR_RES0_TY,       F_ARITH,            OP_TY           },
    [PIR_OP_SUB]               = { "sub",               PIR_RES0_TY,       F_ARITH,            OP_TY           },
    [PIR_OP_MUL]               = { "mul",               PIR_RES0_TY,       F_ARITH,            OP_TY           },
    [PIR_OP_DIV_S]             = { "div_s",             PIR_RES0_TY,       F_SDIV,             OP_TY           },
    [PIR_OP_DIV_U]             = { "div_u",             PIR_RES0_TY,       PIR_FLAG_UNSAFE,    OP_TY           },
    [PIR_OP_REM_S]             = { "rem_s",             PIR_RES0_TY,       F_SDIV,             OP_TY           },
    [PIR_OP_REM_U]             = { "rem_u",             PIR_RES0_TY,       PIR_FLAG_UNSAFE,    OP_TY           },
    [PIR_OP_NEG]               = { "neg",               PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_NOT]               = { "not",               PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ABS]               = { "abs",               PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MIN_S]             = { "min_s",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MIN_U]             = { "min_u",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MAX_S]             = { "max_s",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MAX_U]             = { "max_u",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ADD_SAT_S]         = { "add_sat_s",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ADD_SAT_U]         = { "add_sat_u",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SUB_SAT_S]         = { "sub_sat_s",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SUB_SAT_U]         = { "sub_sat_u",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ADD_OVF_S]         = { "add_ovf_s",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ADD_OVF_U]         = { "add_ovf_u",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SUB_OVF_S]         = { "sub_ovf_s",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SUB_OVF_U]         = { "sub_ovf_u",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MUL_OVF_S]         = { "mul_ovf_s",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MUL_OVF_U]         = { "mul_ovf_u",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MUL_WIDE_U]        = { "mul_wide_u",        PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_MUL_WIDE_S]        = { "mul_wide_s",        PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ADD_CARRY]         = { "add_carry",         PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SUB_BORROW]        = { "sub_borrow",        PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_AND]               = { "and",               PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_OR]                = { "or",                PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_XOR]               = { "xor",               PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SHL]               = { "shl",               PIR_RES0_TY,       F_SHFT,             OP_TY           },
    [PIR_OP_SHR]               = { "shr",               PIR_RES0_TY,       F_SHFT,             OP_TY           },
    [PIR_OP_SAR]               = { "sar",               PIR_RES0_TY,       F_SHFT,             OP_TY           },
    [PIR_OP_ROTL]              = { "rotl",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ROTR]              = { "rotr",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_CLZ]               = { "clz",               PIR_RES0_TY,       PIR_FLAG_NONZERO,   OP_TY           },
    [PIR_OP_CTZ]               = { "ctz",               PIR_RES0_TY,       PIR_FLAG_NONZERO,   OP_TY           },
    [PIR_OP_POPCNT]            = { "popcnt",            PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_BSWAP]             = { "bswap",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_BITREV]            = { "bitrev",            PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FADD]              = { "fadd",              PIR_RES0_TY,       F_FPCON,            OP_TY           },
    [PIR_OP_FSUB]              = { "fsub",              PIR_RES0_TY,       F_FPCON,            OP_TY           },
    [PIR_OP_FMUL]              = { "fmul",              PIR_RES0_TY,       F_FPCON,            OP_TY           },
    [PIR_OP_FDIV]              = { "fdiv",              PIR_RES0_TY,       PIR_FLAG_FAST,      OP_TY           },
    [PIR_OP_FNEG]              = { "fneg",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FABS]              = { "fabs",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FMIN]              = { "fmin",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FMAX]              = { "fmax",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FSQRT]             = { "fsqrt",             PIR_RES0_TY,       PIR_FLAG_FAST,      OP_TY           },
    [PIR_OP_FMA]               = { "fma",               PIR_RES0_TY,       F_FPCON,            OP_TY           },
    [PIR_OP_FLOOR]             = { "floor",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_CEIL]              = { "ceil",              PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FTRUNC]            = { "ftrunc",            PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ROUND]             = { "round",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_CMP_EQ]            = { "cmp_eq",            PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_NE]            = { "cmp_ne",            PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_LT_S]          = { "cmp_lt_s",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_LT_U]          = { "cmp_lt_u",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_LE_S]          = { "cmp_le_s",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_LE_U]          = { "cmp_le_u",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_GT_S]          = { "cmp_gt_s",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_GT_U]          = { "cmp_gt_u",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_GE_S]          = { "cmp_ge_s",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_CMP_GE_U]          = { "cmp_ge_u",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_OEQ]          = { "fcmp_oeq",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_ONE]          = { "fcmp_one",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_OLT]          = { "fcmp_olt",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_OLE]          = { "fcmp_ole",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_OGT]          = { "fcmp_ogt",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_OGE]          = { "fcmp_oge",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_UEQ]          = { "fcmp_ueq",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_UNE]          = { "fcmp_une",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_ULT]          = { "fcmp_ult",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_ULE]          = { "fcmp_ule",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_UGT]          = { "fcmp_ugt",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_FCMP_UGE]          = { "fcmp_uge",          PIR_RES0_CMP,      0u,                 OP_TY           },
    [PIR_OP_SELECT]            = { "select",            PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ZEXT]              = { "zext",              PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_SEXT]              = { "sext",              PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_TRUNC]             = { "trunc",             PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_ICVT_S]            = { "icvt_s",            PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_ICVT_U]            = { "icvt_u",            PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_FPTOSI]            = { "fptosi",            PIR_RES0_TY,       F_SHFT,             OP_CAST         },
    [PIR_OP_FPTOUI]            = { "fptoui",            PIR_RES0_TY,       F_SHFT,             OP_CAST         },
    [PIR_OP_SITOFP]            = { "sitofp",            PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_UITOFP]            = { "uitofp",            PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_FPEXT]             = { "fpext",             PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_FPTRUNC]           = { "fptrunc",           PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_BITCAST]           = { "bitcast",           PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_PTRTOINT]          = { "ptrtoint",          PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_INTTOPTR]          = { "inttoptr",          PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_ADDRSPACECAST]     = { "addrspacecast",     PIR_RES0_TY,       0u,                 OP_CAST         },
    [PIR_OP_SPLAT]             = { "splat",             PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_EXTRACT]           = { "extract",           PIR_RES0_VEC_ELEM, 0u,                 OP_TY           },
    [PIR_OP_INSERT]            = { "insert",            PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_SHUFFLE]           = { "shuffle",           PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ALLOCA]            = { "alloca",            PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_ALLOCA_PTR]        = { "alloca.ptr",        PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_ALLOCA_DYN]        = { "alloca_dyn",        PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_STACKSAVE]         = { "stacksave",         PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_STACKRESTORE]      = { "stackrestore",      PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_FIELD_PTR]         = { "field_ptr",         PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_ELEM_PTR]          = { "elem_ptr",          PIR_RES0_PTR,      0u,                 0u              },
    [PIR_OP_PTR_ADD]           = { "ptr_add",           PIR_RES0_PTR,      PIR_FLAG_INBOUNDS,  OP_TY           },
    [PIR_OP_LOAD]              = { "load",              PIR_RES0_TY,       PIR_FLAG_VOLATILE,  OP_TY           },
    [PIR_OP_STORE]             = { "store",             PIR_RES0_VOID,     PIR_FLAG_VOLATILE,  OP_TY           },
    [PIR_OP_MEMCPY]            = { "memcpy",            PIR_RES0_VOID,     PIR_FLAG_VOLATILE,  0u              },
    [PIR_OP_MEMMOVE]           = { "memmove",           PIR_RES0_VOID,     PIR_FLAG_VOLATILE,  0u              },
    [PIR_OP_MEMSET]            = { "memset",            PIR_RES0_VOID,     PIR_FLAG_VOLATILE,  0u              },
    [PIR_OP_ATOMIC_LOAD]       = { "atomic_load",       PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ATOMIC_STORE]      = { "atomic_store",      PIR_RES0_VOID,     0u,                 OP_TY           },
    [PIR_OP_ATOMIC_RMW]        = { "atomic_rmw",        PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_ATOMIC_CMPXCHG]    = { "atomic_cmpxchg",    PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_FENCE]             = { "fence",             PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_VA_START]          = { "va_start",          PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_VA_ARG]            = { "va_arg",            PIR_RES0_TY,       0u,                 OP_TY           },
    [PIR_OP_VA_ARG_BUF]        = { "va_arg_buf",        PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_VA_COPY]           = { "va_copy",           PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_VA_END]            = { "va_end",            PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_CALL]              = { "call",              PIR_RES0_VOID,     PIR_FLAG_NOUNWIND,  0u              },
    [PIR_OP_CALL_INDIRECT]     = { "call_indirect",     PIR_RES0_VOID,     PIR_FLAG_NOUNWIND,  0u              },
    [PIR_OP_TRAP_IF]           = { "trap_if",           PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_DBG_DECLARE]       = { ".dbg_declare",      PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_DBG_VALUE]         = { ".dbg_value",        PIR_RES0_VOID,     0u,                 0u              },
    [PIR_OP_JMP]               = { "jmp",               PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_BR]                = { "br",                PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_SWITCH]            = { "switch",            PIR_RES0_VOID,     0u,                 (uint8_t)(OP_TY | OP_TERM) },
    [PIR_OP_INVOKE]            = { "invoke",            PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_INVOKE_INDIRECT]   = { "invoke_indirect",   PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_RESUME]            = { "resume",            PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_RET]               = { "ret",               PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_TAILCALL]          = { "tailcall",          PIR_RES0_VOID,     PIR_FLAG_NOUNWIND,  OP_TERM         },
    [PIR_OP_TAILCALL_INDIRECT] = { "tailcall_indirect", PIR_RES0_VOID,     PIR_FLAG_NOUNWIND,  OP_TERM         },
    [PIR_OP_TRAP]              = { "trap",              PIR_RES0_VOID,     0u,                 OP_TERM         },
    [PIR_OP_UNREACHABLE]       = { "unreachable",       PIR_RES0_VOID,     0u,                 OP_TERM         }
};

#undef OP_TY
#undef OP_TERM
#undef OP_CAST
#undef F_ARITH
#undef F_SDIV
#undef F_SHFT

static void print_flags(uint32_t flags, FILE *out) {
    if (flags == PIR_FLAG_NONE) return;
    fputs(" [", out);
    bool first = true;
    for (uint32_t i = 0u; i < PIR_SEM_FLAG_COUNT; ++i) {
        if (flags & PIR_SEM_FLAG_NAMES[i].bit) {
            if (!first) fputs(", ", out);
            fputs(PIR_SEM_FLAG_NAMES[i].name, out);
            first = false;
        }
    }
    fputc(']', out);
}

static void print_cabi_attrs(uint32_t attrs, uint64_t byval_size,
                             uint32_t byval_align, uint32_t stack_align,
                             bool force_stack, uint8_t group_words, FILE *out) {
    if (attrs & PIR_PATTR_NOALIAS) fputs(" noalias", out);
    if (attrs & PIR_PATTR_SIGNEXT) fputs(" signext", out);
    if (attrs & PIR_PATTR_ZEROEXT) fputs(" zeroext", out);
    if (byval_size > 0u)   fprintf(out, " byval_size %" PRIu64, byval_size);
    if (byval_align > 0u)  fprintf(out, " byval_align %u", byval_align);
    if (stack_align > 0u)  fprintf(out, " stack_align %u", stack_align);
    if (force_stack)       fputs(" force_stack", out);
    if (group_words > 0u)  fprintf(out, " group_words %u", (unsigned)group_words);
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
        case PIR_OPER_IMM_FLOAT: {
            PirScalarType fsc = (op->type.kind == PIR_TYPE_VECTOR)
                                ? pir_vec_elem_scalar(op->type.u.vec)
                                : (op->type.kind == PIR_TYPE_SCALAR ? op->type.u.scalar : PIR_SCALAR_F64);
            uint64_t fbits = (fsc == PIR_SCALAR_F32 && op->u.imm_float.has_f32_bits)
                             ? (uint64_t)op->u.imm_float.f32_bits
                             : op->u.imm_float.bits;
            self_typed_bits = print_float_bits(fbits, op->type, out);
            break;
        }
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
    print_cabi_attrs(op->call_attrs, op->call_byval_size, op->call_byval_align,
                     op->call_stack_align, op->call_force_stack, op->call_group_words, out);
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
        print_cabi_attrs(params[i].attrs, params[i].abi_byval_size, params[i].abi_byval_align,
                         params[i].abi_stack_align, params[i].abi_force_stack,
                         params[i].abi_group_words, out);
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
        print_escaped_cstr(sec, out);
    }
    for (uint32_t i = 0u; i < PIR_FUNC_ATTR_COUNT; ++i) {
        if (attrs & PIR_FUNC_ATTR_NAMES[i].bit) {
            fprintf(out, ", %s", PIR_FUNC_ATTR_NAMES[i].name);
        }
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

    bool can_append = (dc->cur_dir == dk && data_dir_coalescable(dk) && dc->cur_count < 8u &&
                       it->kind != PIR_GITEM_BYTES);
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
                PirScalarType fsc = (dk == DATA_DIR_F16) ? PIR_SCALAR_F16
                                  : (dk == DATA_DIR_F32) ? PIR_SCALAR_F32 : PIR_SCALAR_F64;
                uint64_t fbits = pir_gitem_float_bits(it, fsc);
                print_float_bits(fbits, pir_type_scalar(fsc), dc->out);
            } else {
                print_u128(it->int_hi, it->int_lo, it->int_neg, dc->out);
            }
            break;
        case PIR_GITEM_FLOAT: {
            PirScalarType fsc = pir_scalar_is_float(eff_sc) ? eff_sc : PIR_SCALAR_F64;
            uint64_t fbits = pir_gitem_float_bits(it, fsc);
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

    if (!data_dir_coalescable(dk) || it->kind == PIR_GITEM_BYTES) {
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

static void print_call_head_and_args(const PirModule *mod, const PirFunction *fn,
                                     const PirInst *inst, bool is_indirect, FILE *out) {
    fputc(' ', out);
    if (is_indirect) {
        if (inst->sig_id < mod->sigs.len) {
            print_global_sym(mod->sigs.data[inst->sig_id].name, out);
        } else {
            fputs("@<invalid_sig>", out);
        }
        fputs(", ", out);
        print_operand(mod, fn, &inst->operands[0], out);
    } else {
        print_operand(mod, fn, &inst->operands[0], out);
        if (inst->sig_id != PIR_INVALID_ID && inst->sig_id < mod->sigs.len) {
            fputs(" : ", out);
            print_global_sym(mod->sigs.data[inst->sig_id].name, out);
        }
    }
    fputc('(', out);
    for (uint32_t k = 1u; k < inst->operand_count; ++k) {
        if (k > 1u) fputs(", ", out);
        print_operand_tagged(mod, fn, &inst->operands[k], out);
    }
    fputc(')', out);
}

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

    fputs(pir_op_name(inst->op), out);

    /* Print opcode sub-op / type suffix where syntactically expected. */
    if (inst->op == PIR_OP_ATOMIC_RMW) {
        fprintf(out, ".%s.", pir_rmw_op_name(inst->rmw_op));
        pir_print_type(mod, inst->ty, out);
    } else if ((pir_op_info(inst->op)->props & PIR_OP_PROP_HAS_TYPE_SUFFIX) != 0u) {
        fputc('.', out);
        pir_print_type(mod, inst->ty, out);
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
            if (inst->tbaa != 0u) fprintf(out, ", tbaa %u", (unsigned)inst->tbaa);
            print_flags(inst->flags, out);
            break;
        case PIR_OP_STORE:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fprintf(out, ", align %u", inst->align);
            if (inst->tbaa != 0u) fprintf(out, ", tbaa %u", (unsigned)inst->tbaa);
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
            fprintf(out, " [%s]", pir_mem_order_name(inst->order));
            break;
        case PIR_OP_ATOMIC_STORE:
        case PIR_OP_ATOMIC_RMW:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fprintf(out, " [%s]", pir_mem_order_name(inst->order));
            break;
        case PIR_OP_ATOMIC_CMPXCHG:
            fputc(' ', out);
            print_operand(mod, fn, &inst->operands[0], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[1], out);
            fputs(", ", out);
            print_operand(mod, fn, &inst->operands[2], out);
            fprintf(out, " [%s, %s]", pir_mem_order_name(inst->order),
                    pir_mem_order_name(inst->fail_order));
            break;
        case PIR_OP_FENCE:
            fprintf(out, " [%s]", pir_mem_order_name(inst->order));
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
        case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TAILCALL_INDIRECT:
            print_call_head_and_args(mod, fn, inst,
                                     inst->op == PIR_OP_CALL_INDIRECT ||
                                     inst->op == PIR_OP_TAILCALL_INDIRECT, out);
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
        case PIR_OP_INVOKE_INDIRECT:
            print_call_head_and_args(mod, fn, inst, inst->op == PIR_OP_INVOKE_INDIRECT, out);
            fputs(", then ", out);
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
                print_escaped_cstr(r->u.cu.producer, out);
                fputs(", lang=", out);
                print_escaped_cstr(r->u.cu.lang, out);
                fputs(", dir=", out);
                print_escaped_cstr(r->u.cu.dir, out);
                fprintf(out, ", opt=%u\n", r->u.cu.opt);
                break;
            case PIR_DBG_NAMESPACE:
                fprintf(out, ".dbg_namespace !%s, name=", r->id_name);
                print_escaped_cstr(r->u.ns.name, out);
                fprintf(out, ", parent=!%s, file=%u, line=%u\n",
                        dbg_id_name(mod, r->u.ns.parent), r->u.ns.file, r->u.ns.line);
                break;
            case PIR_DBG_FUNC:
                fprintf(out, ".dbg_proc !%s, name=", r->id_name);
                print_escaped_cstr(r->u.func.name, out);
                if (r->u.func.link) {
                    fputs(", link=", out);
                    print_escaped_cstr(r->u.func.link, out);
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
                print_escaped_cstr(r->u.base.name, out);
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
                    print_escaped_cstr(r->u.derived.name, out);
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
                print_escaped_cstr(r->u.composite.name, out);
                fprintf(out, ", bytes=%" PRIu64 ", align=%u, file=%u, line=%u\n",
                        r->u.composite.bytes, r->u.composite.align,
                        r->u.composite.file, r->u.composite.line);
                for (uint32_t m = 0u; m < r->u.composite.member_count; ++m) {
                    const PirDbgMember *mb = &r->u.composite.members[m];
                    fputs("    .dbg_member name=", out);
                    print_escaped_cstr(mb->name, out);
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
                print_escaped_cstr(r->u.en.name, out);
                fprintf(out, ", base=!%s, bytes=%" PRIu64 ", file=%u, line=%u\n",
                        dbg_id_name(mod, r->u.en.base), r->u.en.bytes,
                        r->u.en.file, r->u.en.line);
                for (uint32_t v = 0u; v < r->u.en.variant_count; ++v) {
                    const PirDbgVariant *vr = &r->u.en.variants[v];
                    fputs("    .dbg_variant name=", out);
                    print_escaped_cstr(vr->name, out);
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
                print_escaped_cstr(r->u.subrange.name, out);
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
                print_escaped_cstr(r->u.global.name, out);
                fprintf(out, ", type=!%s, file=%u, line=%u, scope=!%s\n",
                        dbg_id_name(mod, r->u.global.type_id),
                        r->u.global.file, r->u.global.line,
                        dbg_id_name(mod, r->u.global.scope));
                break;
            case PIR_DBG_VAR:
                fprintf(out, ".dbg_var !%s, name=", r->id_name);
                print_escaped_cstr(r->u.var.name, out);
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
        print_escaped_cstr(mod->target_triple, out);
        fputc('\n', out);
        emitted_any = true;
    }

    for (uint32_t i = 0u; i < mod->files.len; ++i) {
        fprintf(out, ".file %u, ", mod->files.data[i].id);
        print_escaped_cstr(mod->files.data[i].path, out);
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
                print_escaped_cstr(g->section, out);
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
            print_escaped_cstr(mod->module_asms.data[i], out);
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
            print_escaped_cstr(fn->naked_asm, out);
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
