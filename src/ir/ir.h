/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_IR_IR_H
#define PIR_IR_IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/arena.h"
#include "common/diag.h"
#include "common/vec.h"

/* =========================================================================
 * 1. Dense Arena Handles
 * ========================================================================= */

typedef uint32_t PirValueId;
typedef uint32_t PirBlockId;
typedef uint32_t PirInstId;
typedef uint32_t PirTypeId;
typedef uint32_t PirSigId;
typedef uint32_t PirGlobalId;
typedef uint32_t PirFuncId;
typedef uint32_t PirFileId;

#define PIR_INVALID_ID ((uint32_t)0xFFFFFFFFu)

typedef PIR_VEC(PirValueId) PirValueIdVec;
typedef PIR_VEC(PirInstId)  PirInstIdVec;
typedef PIR_VEC(PirBlockId) PirBlockIdVec;

/* =========================================================================
 * 2. Type System (PIR v1.0.0)
 * ========================================================================= */

typedef enum {
    PIR_SCALAR_VOID = 0,
    PIR_SCALAR_I8,
    PIR_SCALAR_I16,
    PIR_SCALAR_I32,
    PIR_SCALAR_I64,
    PIR_SCALAR_I128,   /* HIR only; legalized to i64 pairs in LIR */
    PIR_SCALAR_IPTR,   /* HIR only; resolved to i16/i32/i64 at lowering pass 0 */
    PIR_SCALAR_F16,    /* HIR only; legalized via f32 + i16 storage in LIR */
    PIR_SCALAR_F32,
    PIR_SCALAR_F64,
    PIR_SCALAR_PTR,
    PIR_SCALAR_VALIST  /* HIR only; opaque target va_list */
} PirScalarType;

typedef enum {
    PIR_VEC_NONE = 0,
    /* 64-bit vectors */
    PIR_VEC_V8I8,
    PIR_VEC_V4I16,
    PIR_VEC_V2I32,
    PIR_VEC_V2F32,
    /* 128-bit baseline vectors (SSE2 / NEON / WASM) */
    PIR_VEC_V16I8,
    PIR_VEC_V8I16,
    PIR_VEC_V4I32,
    PIR_VEC_V2I64,
    PIR_VEC_V4F32,
    PIR_VEC_V2F64,
    /* 256-bit vectors (AVX2; split to 128-bit or scalarized in LIR) */
    PIR_VEC_V32I8,
    PIR_VEC_V16I16,
    PIR_VEC_V8I32,
    PIR_VEC_V4I64,
    PIR_VEC_V8F32,
    PIR_VEC_V4F64,
    /* 512-bit vectors (AVX-512; split to 256/128-bit or scalarized in LIR) */
    PIR_VEC_V64I8,
    PIR_VEC_V32I16,
    PIR_VEC_V16I32,
    PIR_VEC_V8I64,
    PIR_VEC_V16F32,
    PIR_VEC_V8F64
} PirVecType;

typedef enum {
    PIR_TYPE_SCALAR = 0,
    PIR_TYPE_VECTOR,
    PIR_TYPE_NAMED_AGG /* HIR only: references Module.agg_types[agg_id] */
} PirTypeKind;

typedef struct {
    PirTypeKind kind;
    uint16_t    addrspace; /* Non-zero only for PIR_SCALAR_PTR (ptr<N>) */
    union {
        PirScalarType scalar;
        PirVecType    vec;
        PirTypeId     agg_id;
    } u;
} PirType;

static inline PirType pir_type_scalar(PirScalarType s) {
    PirType t;
    t.kind      = PIR_TYPE_SCALAR;
    t.addrspace = 0u;
    t.u.scalar  = s;
    return t;
}

static inline PirType pir_type_ptr_as(uint16_t addrspace) {
    PirType t;
    t.kind      = PIR_TYPE_SCALAR;
    t.addrspace = addrspace;
    t.u.scalar  = PIR_SCALAR_PTR;
    return t;
}

static inline PirType pir_type_vec(PirVecType v) {
    PirType t;
    t.kind      = PIR_TYPE_VECTOR;
    t.addrspace = 0u;
    t.u.vec     = v;
    return t;
}

static inline PirType pir_type_agg(PirTypeId id) {
    PirType t;
    t.kind      = PIR_TYPE_NAMED_AGG;
    t.addrspace = 0u;
    t.u.agg_id  = id;
    return t;
}

typedef enum {
    PIR_AGG_STRUCT = 0,
    PIR_AGG_PACKED_STRUCT,
    PIR_AGG_UNION,
    PIR_AGG_ARRAY,
    PIR_AGG_LAYOUT
} PirAggKind;

typedef struct {
    const char *name;         /* Without '@' sigil; NULL for anonymous array */
    uint32_t    src_line;
    PirAggKind  kind;
    /* For STRUCT / PACKED_STRUCT / UNION / LAYOUT */
    PirType    *fields;
    uint64_t   *field_offsets; /* For LAYOUT: explicit byte offset per field */
    uint32_t    field_count;
    uint64_t    explicit_size; /* For LAYOUT: explicit total byte size */
    /* For ARRAY */
    PirType     elem_type;
    uint64_t    array_len;
    /* Optional minimum alignment override (0 = natural alignment; for LAYOUT = explicit align) */
    uint32_t    min_align;
    /* Optional ABI hint: force MEMORY class on SysV AMD64 (e.g. <=2B _Atomic/FAM structs) */
    bool        abi_memory;
} PirAggDef;

/* =========================================================================
 * 3. Linkage, Calling Conventions, Attributes & Semantic Flags
 * ========================================================================= */

#define PIR_RAW_SYM_PREFIX '\x01'

static inline bool pir_sym_is_raw(const char *name) {
    return name != NULL && name[0] == PIR_RAW_SYM_PREFIX;
}

typedef enum {
    PIR_LINK_INTERNAL = 0,
    PIR_LINK_EXPORT,
    PIR_LINK_HIDDEN,
    PIR_LINK_EXTERN,
    PIR_LINK_WEAK
} PirLinkage;

typedef enum {
    PIR_CC_INTERNAL = 0,
    PIR_CC_C
} PirCallingConv;

typedef enum {
    PIR_PARAM_NORMAL = 0,
    PIR_PARAM_BYVAL,          /* HIR only: ptr to caller struct passed by C value */
    PIR_PARAM_RETBUF          /* HIR only: ptr to caller return buffer (sret/regs) */
} PirParamAbiKind;

typedef enum {
    PIR_PATTR_NONE     = 0u,
    PIR_PATTR_NOALIAS  = 1u << 0,
    PIR_PATTR_SIGNEXT  = 1u << 1,
    PIR_PATTR_ZEROEXT  = 1u << 2
} PirParamAttrs;

typedef enum {
    PIR_FATTR_NONE          = 0u,
    PIR_FATTR_NOUNWIND      = 1u << 0,
    PIR_FATTR_NORETURN      = 1u << 1,
    PIR_FATTR_READONLY      = 1u << 2,
    PIR_FATTR_RET_SIGNEXT   = 1u << 3,
    PIR_FATTR_RET_ZEROEXT   = 1u << 4,
    PIR_FATTR_INLINE        = 1u << 5,
    PIR_FATTR_NOINLINE      = 1u << 6,
    PIR_FATTR_NAKED         = 1u << 7,
    PIR_FATTR_RETURNS_TWICE = 1u << 8
} PirFuncAttrs;

typedef struct {
    const char     *name;       /* Optional in sig/extern */
    PirType         type;       /* Machine type (must be ptr for BYVAL/RETBUF) */
    PirParamAbiKind abi_kind;
    PirType         abi_type;   /* Underlying aggregate or va_list for BYVAL/RETBUF */
    uint32_t        attrs;      /* PirParamAttrs bitmask */
    PirValueId      val_id;     /* Bound ValueId in defined functions */
    uint32_t        abi_stack_align; /* Lowered stack alignment override (0 = default) */
    uint64_t        abi_byval_size;  /* SysV x64 MEMORY-class inline stack byval size (0 = none) */
    uint32_t        abi_byval_align; /* SysV x64 MEMORY-class inline stack byval alignment */
    bool            abi_force_stack; /* Force parameter onto stack (e.g., SysV i128 spill) */
    uint8_t         abi_group_words; /* AVR multi-word C ABI arg group count on first word (0/1 = single) */
} PirParamDecl;

typedef enum {
    PIR_CABI_RET_NONE = 0,      /* Normal scalar/vec/multi-reg/void return */
    PIR_CABI_RET_SRET_X8,       /* Param 0 is hidden indirect return ptr passed in x8 (ARM64) */
    PIR_CABI_RET_SRET_RAX       /* Param 0 is hidden sret ptr in rdi; callee returns it in rax (x64) */
} PirCabiRetKind;

typedef struct {
    PirCabiRetKind kind;
    uint64_t       agg_size;    /* Exact byte size of aggregate */
    uint32_t       agg_align;   /* Natural alignment of aggregate */
} PirCabiRetInfo;

typedef struct {
    const char     *name;       /* Without '@' sigil */
    uint32_t        src_line;
    PirCallingConv  cc;
    uint32_t        attrs;      /* PirFuncAttrs bitmask */
    PirParamDecl   *params;
    uint32_t        param_count;
    bool            is_variadic;
    PirType         ret_type;
    PirType        *ret_types;  /* Non-NULL when ret_count >= 2 (arena-allocated) */
    uint32_t        ret_count;  /* 0 = void/derive from ret_type, >=2 = multi-value */
    PirCabiRetInfo  cabi_ret;
} PirSigDef;

typedef enum {
    PIR_FLAG_NONE     = 0u,
    PIR_FLAG_WRAP     = 1u << 0, /* div_s/rem_s wrap INT_MIN/-1 */
    PIR_FLAG_TRAP     = 1u << 1, /* shifts, fptosi/fptoui trap */
    PIR_FLAG_TRAP_S   = 1u << 2, /* add/sub/mul signed trap */
    PIR_FLAG_TRAP_U   = 1u << 3, /* add/sub/mul unsigned trap */
    PIR_FLAG_UNSAFE   = 1u << 4, /* div/rem, shifts, fptosi/fptoui UB */
    PIR_FLAG_UNSAFE_S = 1u << 5, /* add/sub/mul signed UB */
    PIR_FLAG_UNSAFE_U = 1u << 6, /* add/sub/mul unsigned UB */
    PIR_FLAG_FAST     = 1u << 7, /* float fast-math */
    PIR_FLAG_INBOUNDS = 1u << 8, /* ptr_add inbounds provenance */
    PIR_FLAG_VOLATILE = 1u << 9, /* load/store/mem* volatile */
    PIR_FLAG_NOUNWIND = 1u << 10,/* call-site nounwind */
    PIR_FLAG_NONZERO  = 1u << 11 /* clz/ctz nonzero input */
} PirSemFlags;

typedef enum {
    PIR_ORDER_NONE    = 0,
    PIR_ORDER_RELAXED,
    PIR_ORDER_ACQUIRE,
    PIR_ORDER_RELEASE,
    PIR_ORDER_ACQ_REL,
    PIR_ORDER_SEQ_CST
} PirMemOrder;

typedef enum {
    PIR_RMW_ADD = 0,
    PIR_RMW_SUB,
    PIR_RMW_AND,
    PIR_RMW_OR,
    PIR_RMW_XOR,
    PIR_RMW_XCHG,
    PIR_RMW_NAND,
    PIR_RMW_MIN_S,
    PIR_RMW_MIN_U,
    PIR_RMW_MAX_S,
    PIR_RMW_MAX_U
} PirRmwOp;

/* =========================================================================
 * 4. Opcodes (Exhaustive enum for -Werror=switch-enum)
 * ========================================================================= */

typedef enum {
    /* Constants, Copies & Addresses */
    PIR_OP_CONST = 0,
    PIR_OP_COPY,
    PIR_OP_ADDR,

    /* Integer arithmetic (scalar & vector) */
    PIR_OP_ADD,
    PIR_OP_SUB,
    PIR_OP_MUL,
    PIR_OP_DIV_S,
    PIR_OP_DIV_U,
    PIR_OP_REM_S,
    PIR_OP_REM_U,
    PIR_OP_NEG,
    PIR_OP_NOT,
    PIR_OP_ABS,
    PIR_OP_MIN_S,
    PIR_OP_MIN_U,
    PIR_OP_MAX_S,
    PIR_OP_MAX_U,
    PIR_OP_ADD_SAT_S,
    PIR_OP_ADD_SAT_U,
    PIR_OP_SUB_SAT_S,
    PIR_OP_SUB_SAT_U,

    /* Checked overflow arithmetic (2 results: %val, %ovf: i8) */
    PIR_OP_ADD_OVF_S,
    PIR_OP_ADD_OVF_U,
    PIR_OP_SUB_OVF_S,
    PIR_OP_SUB_OVF_U,
    PIR_OP_MUL_OVF_S,
    PIR_OP_MUL_OVF_U,

    /* LIR i128-legalization arithmetic primitives (2 results) */
    PIR_OP_MUL_WIDE_U,        /* %lo, %hi */
    PIR_OP_MUL_WIDE_S,        /* %lo, %hi */
    PIR_OP_ADD_CARRY,         /* %sum, %cout */
    PIR_OP_SUB_BORROW,        /* %dif, %bout */

    /* Bitwise & shifts (scalar & vector) */
    PIR_OP_AND,
    PIR_OP_OR,
    PIR_OP_XOR,
    PIR_OP_SHL,
    PIR_OP_SHR,
    PIR_OP_SAR,
    PIR_OP_ROTL,
    PIR_OP_ROTR,

    /* Bit manipulation */
    PIR_OP_CLZ,
    PIR_OP_CTZ,
    PIR_OP_POPCNT,
    PIR_OP_BSWAP,
    PIR_OP_BITREV,

    /* Floating-point arithmetic (scalar & vector) */
    PIR_OP_FADD,
    PIR_OP_FSUB,
    PIR_OP_FMUL,
    PIR_OP_FDIV,
    PIR_OP_FNEG,
    PIR_OP_FABS,
    PIR_OP_FMIN,
    PIR_OP_FMAX,
    PIR_OP_FSQRT,
    PIR_OP_FMA,
    PIR_OP_FLOOR,
    PIR_OP_CEIL,
    PIR_OP_FTRUNC,            /* Float round-toward-zero: ftrunc.<F> */
    PIR_OP_ROUND,

    /* Integer comparisons */
    PIR_OP_CMP_EQ,
    PIR_OP_CMP_NE,
    PIR_OP_CMP_LT_S,
    PIR_OP_CMP_LT_U,
    PIR_OP_CMP_LE_S,
    PIR_OP_CMP_LE_U,
    PIR_OP_CMP_GT_S,
    PIR_OP_CMP_GT_U,
    PIR_OP_CMP_GE_S,
    PIR_OP_CMP_GE_U,

    /* Float comparisons (Ordered & Unordered) */
    PIR_OP_FCMP_OEQ,
    PIR_OP_FCMP_ONE,
    PIR_OP_FCMP_OLT,
    PIR_OP_FCMP_OLE,
    PIR_OP_FCMP_OGT,
    PIR_OP_FCMP_OGE,
    PIR_OP_FCMP_UEQ,
    PIR_OP_FCMP_UNE,
    PIR_OP_FCMP_ULT,
    PIR_OP_FCMP_ULE,
    PIR_OP_FCMP_UGT,
    PIR_OP_FCMP_UGE,

    /* Selection */
    PIR_OP_SELECT,

    /* Conversions & bitcasts */
    PIR_OP_ZEXT,
    PIR_OP_SEXT,
    PIR_OP_TRUNC,
    PIR_OP_ICVT_S,            /* HIR only: portable signed integer width cast */
    PIR_OP_ICVT_U,            /* HIR only: portable unsigned integer width cast */
    PIR_OP_FPTOSI,
    PIR_OP_FPTOUI,
    PIR_OP_SITOFP,
    PIR_OP_UITOFP,
    PIR_OP_FPEXT,
    PIR_OP_FPTRUNC,
    PIR_OP_BITCAST,
    PIR_OP_PTRTOINT,
    PIR_OP_INTTOPTR,
    PIR_OP_ADDRSPACECAST,

    /* SIMD lane operations */
    PIR_OP_SPLAT,
    PIR_OP_EXTRACT,
    PIR_OP_INSERT,
    PIR_OP_SHUFFLE,

    /* Stack & memory operations */
    PIR_OP_ALLOCA,            /* HIR: alloca <type> [, align N] */
    PIR_OP_ALLOCA_PTR,        /* LIR: alloca.ptr <bytes>, align <N> */
    PIR_OP_ALLOCA_DYN,        /* Dynamic stack alloc: %bytes, align <N> */
    PIR_OP_STACKSAVE,
    PIR_OP_STACKRESTORE,
    PIR_OP_FIELD_PTR,         /* HIR only */
    PIR_OP_ELEM_PTR,          /* HIR only */
    PIR_OP_PTR_ADD,           /* HIR & LIR */
    PIR_OP_LOAD,
    PIR_OP_STORE,
    PIR_OP_MEMCPY,            /* HIR only */
    PIR_OP_MEMMOVE,           /* HIR only */
    PIR_OP_MEMSET,            /* HIR only */

    /* Atomics & fences */
    PIR_OP_ATOMIC_LOAD,
    PIR_OP_ATOMIC_STORE,
    PIR_OP_ATOMIC_RMW,
    PIR_OP_ATOMIC_CMPXCHG,    /* 2 results: %old, %ok: i8 */
    PIR_OP_FENCE,

    /* Varargs */
    PIR_OP_VA_START,          /* HIR & LIR */
    PIR_OP_VA_ARG,            /* HIR only */
    PIR_OP_VA_ARG_BUF,        /* HIR only */
    PIR_OP_VA_COPY,           /* HIR only */
    PIR_OP_VA_END,            /* HIR only */

    /* Calls, traps, and non-semantic debug bindings */
    PIR_OP_CALL,
    PIR_OP_CALL_INDIRECT,
    PIR_OP_TRAP_IF,           /* Non-terminator: trap if i8 cond != 0 */
    PIR_OP_DBG_DECLARE,       /* Non-semantic: bind !var to memory slot ptr */
    PIR_OP_DBG_VALUE,         /* Non-semantic: bind !var to SSA value / undef / imm */

    /* Terminators */
    PIR_OP_JMP,
    PIR_OP_BR,
    PIR_OP_SWITCH,
    PIR_OP_INVOKE,            /* HIR only */
    PIR_OP_INVOKE_INDIRECT,   /* HIR only */
    PIR_OP_RESUME,            /* HIR only */
    PIR_OP_RET,
    PIR_OP_TAILCALL,          /* Guaranteed tail call (cc "internal") */
    PIR_OP_TAILCALL_INDIRECT, /* Guaranteed indirect tail call (cc "internal") */
    PIR_OP_TRAP,
    PIR_OP_UNREACHABLE
} PirOpcode;

/* =========================================================================
 * 5. Operands, Values, Instructions, Blocks, Functions, Globals, Module
 * ========================================================================= */

typedef enum {
    PIR_OPER_VAL = 0,
    PIR_OPER_IMM_INT,         /* 128-bit integer split into lo/hi for C99 portability */
    PIR_OPER_IMM_FLOAT,       /* IEEE 754 bit pattern (f32 in low 32 bits, f64 in 64) */
    PIR_OPER_SYM,             /* Global/Function symbol + constant byte offset */
    PIR_OPER_INVOKE_RET,      /* Reserved `ret` placeholder on invoke `then` edge */
    PIR_OPER_INVOKE_EXN,      /* Reserved `exn` placeholder on invoke `unwind` edge */
    PIR_OPER_UNDEF            /* Undefined arbitrary bit pattern of expected type */
} PirOperandKind;

typedef struct {
    PirOperandKind kind;
    PirType        type;      /* Resolved type (including variadic typed literals) */
    bool           has_explicit_type; /* Variadic explicit `: <type>` tag */
    PirParamAbiKind call_abi; /* Optional byval(@T) tag at variadic call sites */
    PirType         call_abi_type;
    uint32_t        call_attrs;       /* Optional signext/zeroext on variadic i8/i16 call args */
    uint64_t        call_byval_size;  /* SysV x64 variadic inline stack byval size (0 = none) */
    uint32_t        call_byval_align; /* SysV x64 variadic inline stack byval alignment */
    uint32_t        call_stack_align; /* Call-site outgoing stack alignment override (0 = default) */
    bool            call_force_stack; /* Force variadic arg onto stack (e.g. SysV i128 at gp==5) */
    uint8_t         call_group_words; /* AVR multi-word C ABI arg group count on first word (0/1 = single) */
    union {
        PirValueId val;
        struct {
            uint64_t lo;
            uint64_t hi;
            bool     is_negative;
        } imm_int;
        struct {
            uint64_t bits;         /* IEEE 754 bits (f32 in low 32, f64 in 64) */
            double   raw_val;      /* Parsed double before f32/f64 narrowing */
            uint32_t f32_bits;     /* Direct strtof IEEE 754 bits (avoids f32 double rounding) */
            bool     has_f32_bits;
            bool     f32_overflow; /* Literal exceeded finite f32 range */
        } imm_float;
        struct {
            const char *name;
            int64_t     offset;
            bool        is_func;
            uint32_t    id;
        } sym;
        struct {
            uint32_t index;
            bool     has_index;
        } invoke_ret;
    } u;
} PirOperand;

typedef struct {
    PirBlockId  target;
    PirOperand *args;
    uint32_t    arg_count;
} PirBranchTarget;

typedef struct {
    uint64_t        lo_lo;
    uint64_t        lo_hi;
    uint64_t        hi_lo;
    uint64_t        hi_hi;
    bool            lo_neg;
    bool            hi_neg;
    bool            is_range;
    bool            is_signed_range;
    PirBranchTarget target;
} PirSwitchCase;

typedef uint32_t PirDbgId;

typedef enum {
    PIR_DBG_NONE = 0,         /* Forward-reference placeholder until defined */
    PIR_DBG_CU,
    PIR_DBG_NAMESPACE,
    PIR_DBG_FUNC,
    PIR_DBG_SCOPE,
    PIR_DBG_LOC,
    PIR_DBG_BASE,
    PIR_DBG_DERIVED,
    PIR_DBG_ARRAY,
    PIR_DBG_COMPOSITE,
    PIR_DBG_ENUM,
    PIR_DBG_SUBRANGE,
    PIR_DBG_FUNC_TYPE,
    PIR_DBG_GLOBAL,
    PIR_DBG_VAR
} PirDbgKind;

typedef enum {
    PIR_DBG_ENC_SIGNED = 0,
    PIR_DBG_ENC_UNSIGNED,
    PIR_DBG_ENC_FLOAT,
    PIR_DBG_ENC_BOOL,
    PIR_DBG_ENC_CHAR,
    PIR_DBG_ENC_UTF,
    PIR_DBG_ENC_ADDRESS
} PirDbgBaseEnc;

typedef enum {
    PIR_DBG_DER_PTR = 0,
    PIR_DBG_DER_REF,
    PIR_DBG_DER_CONST,
    PIR_DBG_DER_VOLATILE,
    PIR_DBG_DER_RESTRICT,
    PIR_DBG_DER_TYPEDEF
} PirDbgDerivedKind;

typedef enum {
    PIR_DBG_COMP_STRUCT = 0,
    PIR_DBG_COMP_UNION,
    PIR_DBG_COMP_CLASS,
    PIR_DBG_COMP_TUPLE
} PirDbgCompositeKind;

typedef enum {
    PIR_DBG_EXPR_DEREF = 0,
    PIR_DBG_EXPR_PLUS_CONST,
    PIR_DBG_EXPR_PIECE
} PirDbgExprKind;

typedef struct {
    PirDbgExprKind kind;
    int64_t        imm;       /* plus_const offset or piece byte_off */
    uint32_t       bits;      /* piece bit size */
} PirDbgExprOp;

typedef struct {
    const char *name;
    PirDbgId    type_id;
    uint64_t    offset;
    uint32_t    bit_offset;
    uint32_t    bit_size;
    bool        has_bitfield;
} PirDbgMember;

typedef struct {
    const char *name;
    int64_t     value;        /* Plain enumerator value or tagged-union discriminant */
    bool        is_tagged;    /* true => { name, disc, type, offset } */
    PirDbgId    type_id;
    uint64_t    offset;
} PirDbgVariant;

typedef struct {
    const char *id_name;      /* Metadata identifier without '!' */
    PirDbgKind  kind;
    uint32_t    src_line;
    union {
        struct { const char *producer; const char *lang; const char *dir; uint32_t opt; } cu;
        struct { const char *name; PirDbgId parent; PirFileId file; uint32_t line; } ns;
        struct { const char *name; const char *link; PirFileId file; uint32_t line; PirDbgId type_id; PirDbgId scope; } func;
        struct { PirDbgId parent; PirFileId file; uint32_t line; uint32_t col; } scope;
        struct { PirFileId file; uint32_t line; uint32_t col; PirDbgId scope; PirDbgId inlined_at; } loc;
        struct { const char *name; uint32_t bits; PirDbgBaseEnc enc; } base;
        struct { PirDbgDerivedKind dkind; PirDbgId base; const char *name; uint32_t bits; } derived;
        struct { PirDbgId elem; uint64_t len; bool has_len; int64_t lower; bool has_lower; } array;
        struct { PirDbgCompositeKind ckind; const char *name; uint64_t bytes; uint32_t align;
                 PirFileId file; uint32_t line; PirDbgMember *members; uint32_t member_count; } composite;
        struct { const char *name; PirDbgId base; uint64_t bytes; PirFileId file; uint32_t line;
                 PirDbgVariant *variants; uint32_t variant_count; } en;
        struct { const char *name; PirDbgId base; int64_t lo; int64_t hi; } subrange;
        struct { PirDbgId ret; PirDbgId *params; uint32_t param_count; } func_type;
        struct { const char *name; PirDbgId type_id; PirFileId file; uint32_t line; PirDbgId scope; } global;
        struct { const char *name; PirDbgId type_id; PirFileId file; uint32_t line; PirDbgId scope; uint32_t arg; } var;
    } u;
} PirDbgRec;

typedef struct {
    PirFileId file_id;
    uint32_t  line;
    uint32_t  col;
    PirDbgId  scope_id;       /* PIR_INVALID_ID if omitted */
    PirDbgId  inlined_at;     /* PIR_INVALID_ID if omitted */
} PirSourceLoc;

typedef struct {
    const char *name;         /* Local name without '%' */
    PirType     type;
    PirBlockId  def_block;
    PirInstId   def_inst;     /* PIR_INVALID_ID if defined as a block parameter */
    uint32_t    param_index;  /* Block param index or result slot (0 or 1) */
} PirValueDef;

typedef struct {
    PirOpcode      op;
    PirType        ty;        /* Primary opcode type suffix */
    uint32_t       flags;     /* PirSemFlags bitmask */
    PirOperand    *operands;
    uint32_t       operand_count;
    PirValueId     results[2];    /* PIR_INVALID_ID if unused */
    PirValueId    *extra_results; /* Results 2..result_count-1 (arena-allocated, NULL when <= 2) */
    uint32_t       result_count;  /* Explicit count when >= 3 (0 => derive from results[0..1]) */
    uint32_t       align;         /* Byte alignment (0 if unspecified) */
    uint64_t       imm_u64;   /* Static field index, alloca byte size, or lane index */
    PirType        aux_type;  /* Aggregate type for alloca/field_ptr/elem_ptr/va_arg_buf */
    PirSigId       sig_id;    /* Signature for call_indirect / invoke indirect */
    PirRmwOp       rmw_op;    /* Sub-op for atomic_rmw */
    PirMemOrder    order;     /* Primary/success memory ordering */
    PirMemOrder    fail_order;/* Failure ordering for atomic_cmpxchg */
    uint8_t       *shuffle_mask;
    uint32_t       shuffle_len;
    /* Branch / terminator payload */
    PirBranchTarget targets[2]; /* jmp:[0], br:[0]=true,[1]=false, invoke:[0]=then,[1]=unwind */
    PirSwitchCase  *switch_cases;
    uint32_t        switch_case_count;
    /* Source debug location index (0 = none) & debug/unwind metadata */
    uint32_t       loc_idx;
    PirDbgId       dbg_var;       /* PIR_INVALID_ID unless DBG_DECLARE / DBG_VALUE */
    PirDbgExprOp  *dbg_expr;
    uint32_t       dbg_expr_count;
    uint32_t       unwind_lpad_id;/* 0 = none, 1..N = LSDA landing-pad id for --unwind=table */
    uint32_t       src_line;  /* .pir file line for diagnostics */
} PirInst;

typedef struct {
    const char   *label;      /* Without '.' sigil */
    uint32_t      src_line;
    PirValueIdVec params;
    PirInstIdVec  insts;
} PirBlock;

typedef struct {
    const char    *name;
    uint32_t       src_line;
    PirLinkage     linkage;
    bool           is_weak_extern;
    const char    *section;   /* NULL if default */
    PirCallingConv cc;
    uint32_t       attrs;     /* PirFuncAttrs */
    PirParamDecl  *params;
    uint32_t       param_count;
    bool           is_variadic;
    PirType        ret_type;
    PirType       *ret_types; /* Non-NULL when ret_count >= 2 (arena-allocated) */
    uint32_t       ret_count; /* 0 = derive from ret_type, >= 2 = multi-value */
    PirCabiRetInfo cabi_ret;
    bool           is_defined;
    const char    *naked_asm; /* Non-NULL for `naked` functions containing raw assembly */
    PirDbgId       dbg_id;    /* PIR_INVALID_ID if no !dbg attachment */

    PIR_VEC(PirBlock)     blocks;
    PIR_VEC(PirInst)      insts;
    PIR_VEC(PirValueDef)  values;
    PIR_VEC(PirSourceLoc) locs;
} PirFunction;

typedef enum {
    PIR_GSEG_RODATA = 0,      /* `data` */
    PIR_GSEG_DATA,            /* `global` */
    PIR_GSEG_TLS              /* `tls` */
} PirGlobalSeg;

typedef enum {
    PIR_GITEM_BYTES = 0,
    PIR_GITEM_ZERO,
    PIR_GITEM_RELOC,          /* ptr @sym [+ offset] */
    PIR_GITEM_REL32,          /* rel32 @sym [+ offset] - @base */
    PIR_GITEM_INT,            /* Integer literal */
    PIR_GITEM_FLOAT           /* Float literal */
} PirGlobalItemKind;

typedef struct {
    PirGlobalItemKind kind;
    PirScalarType     item_scalar; /* Optional explicit scalar type in braced data (VOID = default) */
    const uint8_t    *bytes;
    uint64_t          len;
    const char       *sym_name;
    const char       *rel_base;    /* Base symbol for PIR_GITEM_REL32 */
    int64_t           sym_offset;
    uint64_t          int_lo;
    uint64_t          int_hi;
    bool              int_neg;
    uint64_t          float_bits;
    uint32_t          float32_bits;
    bool              has_f32_bits;
    bool              f32_overflow;
} PirGlobalItem;

typedef struct {
    const char    *name;
    uint32_t       src_line;
    PirLinkage     linkage;
    bool           is_weak_extern;
    PirGlobalSeg   seg;
    uint16_t       addrspace; /* Address space (0 = default RAM, 1 = AVR Flash PROGMEM, etc.) */
    const char    *section;
    uint32_t       align;
    PirType        type;      /* HIR global type; flattened in LIR */
    bool           has_type;
    PirType        extern_type;     /* Type from merged extern decl when def is untyped */
    bool           has_extern_type;
    bool           is_zeroinit;
    bool           is_braced;
    PirGlobalItem *items;
    uint32_t       item_count;
    uint64_t       flat_size; /* original aggregate byte size preserved across lowering */
    PirDbgId       dbg_id;    /* PIR_INVALID_ID if no !dbg attachment */
} PirGlobal;

typedef struct {
    PirFileId   id;
    const char *path;
} PirFileDecl;

typedef struct {
    const char *name;
    const char *target;
    uint32_t    src_line;
    PirLinkage  linkage;
} PirAlias;

typedef struct {
    PirArena              arena;
    const char           *target_triple;
    PIR_VEC(PirFileDecl)  files;
    PIR_VEC(PirAggDef)    agg_types;
    PIR_VEC(PirSigDef)    sigs;
    PIR_VEC(PirGlobal)    globals;
    PIR_VEC(PirAlias)     aliases;
    PIR_VEC(PirFunction)  funcs;
    PIR_VEC(const char *) module_asms;
    PIR_VEC(PirDbgRec)    dbg_recs;
} PirModule;

/* =========================================================================
 * 6. Target & Backend Capabilities
 * ========================================================================= */

typedef enum {
    PIR_ARCH_UNKNOWN = 0,
    PIR_ARCH_X86_64,
    PIR_ARCH_ARM64,
    PIR_ARCH_RV32,
    PIR_ARCH_RV32EC,
    PIR_ARCH_RV64,
    PIR_ARCH_PPC32,
    PIR_ARCH_PPC64,
    PIR_ARCH_AVR,
    PIR_ARCH_MSP430,
    PIR_ARCH_M68K,
    PIR_ARCH_SPARC32,
    PIR_ARCH_SPARC64,
    PIR_ARCH_MIPS32,
    PIR_ARCH_MIPS64,
    PIR_ARCH_S390X,
    PIR_ARCH_LOONGARCH64,
    PIR_ARCH_THUMB2,
    PIR_ARCH_THUMB1,
    PIR_ARCH_ARM32,
    PIR_ARCH_I386,
    PIR_ARCH_XTENSA,
    PIR_ARCH_PIC18,
    PIR_ARCH_PIC16,
    PIR_ARCH_I8051,
    PIR_ARCH_Z80,
    PIR_ARCH_STM8,
    PIR_ARCH_MOS6502,
    PIR_ARCH_MOS65C02,
    PIR_ARCH_MOS65816,
    PIR_ARCH_I8086,
    PIR_ARCH_PIC24
} PirArch;

static inline bool pir_arch_is_mos65(PirArch a) {
    return a == PIR_ARCH_MOS6502 || a == PIR_ARCH_MOS65C02 || a == PIR_ARCH_MOS65816;
}

typedef enum {
    PIR_ARM_ISA_DEFAULT = 0,
    PIR_ARM_ISA_V4T,
    PIR_ARM_ISA_V5TE,
    PIR_ARM_ISA_V6,
    PIR_ARM_ISA_V7A,
    PIR_ARM_ISA_V6M,
    PIR_ARM_ISA_V7M,
    PIR_ARM_ISA_V7EM,
    PIR_ARM_ISA_V8M_BASE,
    PIR_ARM_ISA_V8M_MAIN
} PirArmIsa;

typedef enum {
    PIR_RV32_ISA_DEFAULT = 0, /* rv32imafd (ilp32d) */
    PIR_RV32_ISA_IMAC,        /* rv32imac  (ilp32, soft-float, RVC) */
    PIR_RV32_ISA_IMAFC        /* rv32imafc (ilp32f, HW f32 + soft f64, RVC) */
} PirRv32Isa;

typedef enum {
    PIR_OS_UNKNOWN = 0,
    PIR_OS_LINUX,
    PIR_OS_MACOS,
    PIR_OS_WINDOWS,
    PIR_OS_FREEBSD,
    PIR_OS_OPENBSD,
    PIR_OS_NETBSD,
    PIR_OS_DRAGONFLY,
    PIR_OS_BAREMETAL,
    PIR_OS_UEFI
} PirOs;

static inline bool pir_arch_is_rv32(PirArch a) {
    return a == PIR_ARCH_RV32 || a == PIR_ARCH_RV32EC;
}

static inline bool pir_os_is_bsd(PirOs os) {
    return os == PIR_OS_FREEBSD || os == PIR_OS_OPENBSD ||
           os == PIR_OS_NETBSD  || os == PIR_OS_DRAGONFLY;
}

static inline bool pir_os_is_elf_unix(PirOs os) {
    return os == PIR_OS_LINUX || pir_os_is_bsd(os);
}

static inline bool pir_os_is_win_abi(PirOs os) {
    return os == PIR_OS_WINDOWS || os == PIR_OS_UEFI;
}

static inline bool pir_os_is_coff(PirOs os) {
    return os == PIR_OS_WINDOWS || os == PIR_OS_UEFI;
}

typedef enum {
    PIR_UNWIND_SHADOW_STACK = 0,
    PIR_UNWIND_TABLE
} PirUnwindModel;

typedef struct {
    uint16_t       max_simd_bits;   /* 0, 128, 256, or 512 */
    uint8_t        max_int_bits;    /* 16, 32, or 64 (0 treated as 64) */
    uint8_t        max_ret_regs;    /* Max native LIR multi-value return regs (1..8; 0 treated as 1) */
    PirUnwindModel unwind_model;    /* shadow_stack (default) or table (PC-range rel32 LSDA) */
    bool     has_mul_wide;
    bool     has_add_carry;
    bool     has_ovf_ops;
    bool     has_bitops;
    bool     has_switch;
    bool     has_hw_fp;       /* false -> soft-float legalization (f32->i32, f64->i64) */
    bool     has_hw_f64;      /* false -> soft-float f64->i64 even if has_hw_fp is true (e.g. rv32imafc) */
    bool     has_rvc;         /* true -> emit 16-bit RISC-V compressed (C) instructions */
    bool     has_hw_div;      /* false -> libcall div/rem on native int width */
    bool     has_trap_if;     /* true -> backend lowers PIR_OP_TRAP_IF directly */
    bool     has_trap_arith;  /* true -> backend lowers [trap_s/u/trap] arith/shift/fp2i directly */
    bool     has_tailcall;    /* true -> backend lowers PIR_OP_TAILCALL* directly */
    bool     has_hw_fabs_fsqrt; /* true -> backend lowers scalar fabs/fsqrt directly */
    bool     has_hw_fma;      /* true -> backend lowers scalar fma directly */
    bool     has_hw_vec_fma;  /* true -> backend lowers vector fma directly */
    bool     has_bmi2;        /* true -> x86-64 BMI2 (shlx/shrx/sarx/rorx/mulx/bzhi) */
    bool     has_hw_round_fp; /* true -> backend lowers scalar floor/ceil/trunc/round directly */
    bool     has_hw_fmin_fmax;/* true -> backend lowers scalar fmin/fmax directly */
    bool     has_hw_rot;      /* true -> backend lowers scalar rotl/rotr directly */
    uint8_t  alloc_gpr;       /* Allocatable GP register pool size (from regalloc) */
    uint8_t  alloc_fpr;       /* Allocatable FP/SIMD register pool size (0 if soft-float) */
    uint8_t  addr_hoist_limit;/* LICM GP-pressure limit for hoisting addr across calls (0=off) */
    bool     has_fast_unaligned;   /* true -> unaligned scalar memops are fast (inline memcpy/memset) */
    bool     has_hw_popcnt64;      /* true -> fast 64-bit popcnt (fold SWAR popcnt64 at -O3) */
    bool     prefer_sext_i32;      /* true -> 64-bit ISA stores i32 sign-extended in GPRs */
    bool     prefer_signed_i32_cmp;/* true -> 64-bit ISA favors signed i32 comparisons */
    bool     has_hw_vec_fabs;      /* true -> backend lowers vector fabs directly */
    bool     has_hw_vec_f32;       /* true -> backend has native 32-bit float SIMD */
    bool     has_hw_vec_i64_mul;   /* true -> backend has native 64-bit integer SIMD mul */
    bool     has_hw_bitrev;   /* true -> backend lowers scalar bitrev directly */
} PirBackendCaps;

typedef struct {
    const char    *triple;
    PirArch        arch;
    PirArmIsa      arm_isa;
    PirRv32Isa     rv32_isa;
    PirOs          os;
    uint8_t        ptr_bytes;     /* 2, 4, or 8 */
    bool           is_big_endian;
    uint32_t       va_list_size;
    uint32_t       va_list_align;
    /* Target ABI/verifier properties (eliminates PIR_ARCH_* switches in verify.c) */
    uint8_t        abi_max_multi_ret_regs;
    bool           abi_supports_byval_size;
    bool           abi_supports_sret_x8;
    bool           abi_supports_sret_rax;
    uint16_t       readonly_addrspace;
    bool           forbids_func_reloc_offset;
    PirBackendCaps caps;
} PirTargetSpec;

static inline bool pir_type_is_void(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_VOID;
}

static inline uint32_t pir_ret_list_count(PirType ret_type, uint32_t ret_count) {
    if (ret_count > 1u) return ret_count;
    return pir_type_is_void(ret_type) ? 0u : 1u;
}

static inline PirType pir_ret_list_type(PirType ret_type, const PirType *ret_types,
                                        uint32_t ret_count, uint32_t idx) {
    if (ret_types && idx < ret_count) return ret_types[idx];
    return ret_type;
}

static inline uint32_t pir_fn_ret_count(const PirFunction *fn) {
    return pir_ret_list_count(fn->ret_type, fn->ret_count);
}

static inline PirType pir_fn_ret_type(const PirFunction *fn, uint32_t idx) {
    return pir_ret_list_type(fn->ret_type, fn->ret_types, fn->ret_count, idx);
}

static inline uint32_t pir_sig_ret_count(const PirSigDef *sig) {
    return pir_ret_list_count(sig->ret_type, sig->ret_count);
}

static inline PirType pir_sig_ret_type(const PirSigDef *sig, uint32_t idx) {
    return pir_ret_list_type(sig->ret_type, sig->ret_types, sig->ret_count, idx);
}

static inline void pir_set_ret_types(PirModule *mod, PirType *ret_type_io,
                                     PirType **ret_types_io, uint32_t *ret_count_io,
                                     const PirType *types, uint32_t count) {
    if (count == 0u) {
        *ret_type_io  = pir_type_scalar(PIR_SCALAR_VOID);
        *ret_types_io = NULL;
        *ret_count_io = 0u;
    } else if (count == 1u) {
        *ret_type_io  = types[0];
        *ret_types_io = NULL;
        *ret_count_io = 1u;
    } else {
        PirType *arr = PIR_ARENA_NEW_ARRAY(&mod->arena, PirType, count);
        for (uint32_t i = 0u; i < count; ++i) arr[i] = types[i];
        *ret_type_io  = arr[0];
        *ret_types_io = arr;
        *ret_count_io = count;
    }
}

static inline uint32_t pir_inst_result_count(const PirInst *inst) {
    if (inst->result_count > 0u) return inst->result_count;
    if (inst->results[1] != PIR_INVALID_ID) return 2u;
    if (inst->results[0] != PIR_INVALID_ID) return 1u;
    return 0u;
}

static inline PirValueId pir_inst_result(const PirInst *inst, uint32_t idx) {
    if (idx < 2u) return inst->results[idx];
    return (inst->extra_results && idx < inst->result_count) ? inst->extra_results[idx - 2u] : PIR_INVALID_ID;
}

static inline void pir_inst_set_result(PirInst *inst, uint32_t idx, PirValueId v) {
    if (idx < 2u) {
        inst->results[idx] = v;
    } else if (inst->extra_results && idx < inst->result_count) {
        inst->extra_results[idx - 2u] = v;
    }
}

static inline void pir_inst_alloc_results(PirModule *mod, PirInst *inst, uint32_t count) {
    inst->results[0]    = PIR_INVALID_ID;
    inst->results[1]    = PIR_INVALID_ID;
    inst->extra_results = NULL;
    inst->result_count  = count;
    if (count > 2u) {
        inst->extra_results = PIR_ARENA_NEW_ARRAY(&mod->arena, PirValueId, count - 2u);
        for (uint32_t i = 0u; i < count - 2u; ++i) {
            inst->extra_results[i] = PIR_INVALID_ID;
        }
    }
}

static inline PirScalarType pir_ptr_int_scalar(uint8_t ptr_bytes) {
    if (ptr_bytes == 2u) return PIR_SCALAR_I16;
    if (ptr_bytes == 4u) return PIR_SCALAR_I32;
    return PIR_SCALAR_I64;
}

static inline uint64_t pir_ptr_int_mask(uint8_t ptr_bytes) {
    if (ptr_bytes == 2u) return UINT16_MAX;
    if (ptr_bytes == 4u) return UINT32_MAX;
    return UINT64_MAX;
}

static inline uint64_t pir_max_alloc_bytes(uint8_t ptr_bytes) {
    if (ptr_bytes == 2u) return UINT64_C(1) << 15;
    if (ptr_bytes == 4u) return UINT64_C(1) << 31;
    return UINT64_C(1) << 40;
}

/* =========================================================================
 * 7. Module Lifecycle & Verifier API (Implemented across M0-M1)
 * ========================================================================= */

typedef enum {
    PIR_VERIFY_HIR = 0,
    PIR_VERIFY_MID,
    PIR_VERIFY_LIR
} PirVerifyMode;

static inline void pir_module_init(PirModule *m) {
    pir_arena_init(&m->arena, 65536u);
    m->target_triple = NULL;
    m->files.data     = NULL; m->files.len     = 0u; m->files.cap     = 0u;
    m->agg_types.data = NULL; m->agg_types.len = 0u; m->agg_types.cap = 0u;
    m->sigs.data      = NULL; m->sigs.len      = 0u; m->sigs.cap      = 0u;
    m->globals.data   = NULL; m->globals.len   = 0u; m->globals.cap   = 0u;
    m->aliases.data   = NULL; m->aliases.len   = 0u; m->aliases.cap   = 0u;
    m->funcs.data     = NULL; m->funcs.len     = 0u; m->funcs.cap     = 0u;
    m->module_asms.data = NULL; m->module_asms.len = 0u; m->module_asms.cap = 0u;
    m->dbg_recs.data    = NULL; m->dbg_recs.len    = 0u; m->dbg_recs.cap    = 0u;
}

static inline void pir_module_destroy(PirModule *m) {
    for (uint32_t i = 0u; i < m->funcs.len; ++i) {
        PirFunction *fn = &m->funcs.data[i];
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PIR_VEC_FREE(&fn->blocks.data[b].params);
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
        }
        PIR_VEC_FREE(&fn->blocks);
        PIR_VEC_FREE(&fn->insts);
        PIR_VEC_FREE(&fn->values);
        PIR_VEC_FREE(&fn->locs);
    }
    PIR_VEC_FREE(&m->files);
    PIR_VEC_FREE(&m->agg_types);
    PIR_VEC_FREE(&m->sigs);
    PIR_VEC_FREE(&m->globals);
    PIR_VEC_FREE(&m->aliases);
    PIR_VEC_FREE(&m->funcs);
    PIR_VEC_FREE(&m->module_asms);
    PIR_VEC_FREE(&m->dbg_recs);
    pir_arena_destroy(&m->arena);
}

/* Merge translation unit `src` (with index `tu_index >= 1`) into `dst` (PIR-level LTO). */
bool pir_module_merge(PirModule *dst, const PirModule *src,
                      uint32_t tu_index, PirDiag *diag);

/* =========================================================================
 * 8. Compact Type & Opcode Predicates
 * ========================================================================= */

static inline bool pir_type_eq(PirType a, PirType b) {
    if (a.kind != b.kind) {
        return false;
    }
    switch (a.kind) {
        case PIR_TYPE_SCALAR:
            return a.u.scalar == b.u.scalar &&
                   (a.u.scalar != PIR_SCALAR_PTR || a.addrspace == b.addrspace);
        case PIR_TYPE_VECTOR:    return a.u.vec    == b.u.vec;
        case PIR_TYPE_NAMED_AGG: return a.u.agg_id == b.u.agg_id;
    }
    return false;
}

static inline bool pir_cabi_ret_eq(const PirCabiRetInfo *a, const PirCabiRetInfo *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_CABI_RET_NONE) return true;
    return a->agg_size == b->agg_size && a->agg_align == b->agg_align;
}

static inline bool pir_param_abi_eq(const PirParamDecl *a, const PirParamDecl *b) {
    if (!pir_type_eq(a->type, b->type) || a->abi_kind != b->abi_kind) return false;
    if (a->abi_kind != PIR_PARAM_NORMAL && !pir_type_eq(a->abi_type, b->abi_type)) return false;
    return a->abi_stack_align == b->abi_stack_align &&
           a->abi_byval_size  == b->abi_byval_size  &&
           a->abi_byval_align == b->abi_byval_align &&
           a->abi_force_stack == b->abi_force_stack &&
           a->abi_group_words == b->abi_group_words;
}

static inline bool pir_call_arg_abi_matches_param(const PirOperand *arg, const PirParamDecl *p) {
    return arg->call_byval_size  == p->abi_byval_size  &&
           arg->call_byval_align == p->abi_byval_align &&
           arg->call_stack_align == p->abi_stack_align &&
           arg->call_force_stack == p->abi_force_stack &&
           (arg->call_group_words == 0u || arg->call_group_words == p->abi_group_words);
}

static inline uint32_t pir_inst_target_count(const PirInst *ins) {
    if (ins->op == PIR_OP_JMP) return 1u;
    if (ins->op == PIR_OP_BR || ins->op == PIR_OP_INVOKE ||
        ins->op == PIR_OP_INVOKE_INDIRECT) {
        return 2u;
    }
    if (ins->op == PIR_OP_SWITCH) return 1u + ins->switch_case_count;
    return 0u;
}

static inline PirBranchTarget *pir_inst_target(PirInst *ins, uint32_t idx) {
    if (ins->op == PIR_OP_SWITCH) {
        return (idx == 0u) ? &ins->targets[0] : &ins->switch_cases[idx - 1u].target;
    }
    return &ins->targets[idx];
}

static inline const PirBranchTarget *pir_inst_target_const(const PirInst *ins, uint32_t idx) {
    if (ins->op == PIR_OP_SWITCH) {
        return (idx == 0u) ? &ins->targets[0] : &ins->switch_cases[idx - 1u].target;
    }
    return &ins->targets[idx];
}

static inline bool pir_scalar_is_int(PirScalarType s) {
    switch (s) {
        case PIR_SCALAR_I8:
        case PIR_SCALAR_I16:
        case PIR_SCALAR_I32:
        case PIR_SCALAR_I64:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
            return true;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_F32:
        case PIR_SCALAR_F64:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return false;
    }
    return false;
}

static inline bool pir_scalar_is_float(PirScalarType s) {
    return s == PIR_SCALAR_F16 || s == PIR_SCALAR_F32 || s == PIR_SCALAR_F64;
}

static inline uint32_t pir_scalar_bits(PirScalarType s, uint8_t ptr_bytes) {
    switch (s) {
        case PIR_SCALAR_I8:     return 8u;
        case PIR_SCALAR_I16:
        case PIR_SCALAR_F16:    return 16u;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_F32:    return 32u;
        case PIR_SCALAR_I64:
        case PIR_SCALAR_F64:    return 64u;
        case PIR_SCALAR_I128:   return 128u;
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:    return (uint32_t)ptr_bytes * 8u;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_VALIST: return 0u;
    }
    return 0u;
}

/* Exact IEEE-754 binary32 -> binary16 (round-to-nearest-even) and binary16 -> binary32. */
static inline uint16_t pir_f32_to_f16_bits(uint32_t f32) {
    uint32_t sign = (f32 >> 16u) & 0x8000u;
    uint32_t exp  = (f32 >> 23u) & 0xFFu;
    uint32_t mant = f32 & 0x7FFFFFu;
    if (exp == 0xFFu) {
        if (mant == 0u) return (uint16_t)(sign | 0x7C00u); /* Inf */
        uint16_t qnan = (uint16_t)((mant >> 13u) | 0x0200u);
        return (uint16_t)(sign | 0x7C00u | (qnan ? qnan : 1u));
    }
    int32_t e = (int32_t)exp - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7C00u); /* Overflow -> Inf */
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign; /* Underflow -> signed zero */
        uint32_t m = mant | 0x800000u;
        uint32_t shift = (uint32_t)(14 - e);
        uint32_t half = UINT32_C(1) << (shift - 1u);
        uint32_t rem  = m & ((UINT32_C(1) << shift) - 1u);
        uint32_t res  = m >> shift;
        if (rem > half || (rem == half && (res & 1u) != 0u)) res++;
        return (uint16_t)(sign | res);
    }
    uint32_t rem = mant & 0x1FFFu;
    uint32_t res = ((uint32_t)e << 10u) | (mant >> 13u);
    if (rem > 0x1000u || (rem == 0x1000u && (res & 1u) != 0u)) res++;
    return (uint16_t)(sign | res);
}

static inline uint32_t pir_f16_to_f32_bits(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16u;
    uint32_t exp  = (h >> 10u) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    if (exp == 0u) {
        if (mant == 0u) return sign;
        uint32_t e = 127u - 14u;
        while ((mant & 0x400u) == 0u) { mant <<= 1u; e--; }
        mant &= 0x3FFu;
        return sign | (e << 23u) | (mant << 13u);
    }
    if (exp == 31u) {
        if (mant == 0u) return sign | 0x7F800000u;
        return sign | 0x7FC00000u | (mant << 13u);
    }
    return sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
}

static inline PirScalarType pir_vec_elem_scalar(PirVecType v) {
    switch (v) {
        case PIR_VEC_V8I8:  case PIR_VEC_V16I8:  case PIR_VEC_V32I8:  case PIR_VEC_V64I8:  return PIR_SCALAR_I8;
        case PIR_VEC_V4I16: case PIR_VEC_V8I16:  case PIR_VEC_V16I16: case PIR_VEC_V32I16: return PIR_SCALAR_I16;
        case PIR_VEC_V2I32: case PIR_VEC_V4I32:  case PIR_VEC_V8I32:  case PIR_VEC_V16I32: return PIR_SCALAR_I32;
        case PIR_VEC_V2I64: case PIR_VEC_V4I64:  case PIR_VEC_V8I64:                       return PIR_SCALAR_I64;
        case PIR_VEC_V2F32: case PIR_VEC_V4F32:  case PIR_VEC_V8F32:  case PIR_VEC_V16F32: return PIR_SCALAR_F32;
        case PIR_VEC_V2F64: case PIR_VEC_V4F64:  case PIR_VEC_V8F64:                       return PIR_SCALAR_F64;
        case PIR_VEC_NONE:                                                                 return PIR_SCALAR_VOID;
    }
    return PIR_SCALAR_VOID;
}

static inline uint32_t pir_vec_lanes(PirVecType v) {
    switch (v) {
        case PIR_VEC_V2I32:  case PIR_VEC_V2F32:  case PIR_VEC_V2I64:  case PIR_VEC_V2F64: return 2u;
        case PIR_VEC_V4I16:  case PIR_VEC_V4I32:  case PIR_VEC_V4F32:  case PIR_VEC_V4I64:
        case PIR_VEC_V4F64:  return 4u;
        case PIR_VEC_V8I8:   case PIR_VEC_V8I16:  case PIR_VEC_V8I32:  case PIR_VEC_V8F32:
        case PIR_VEC_V8I64:  case PIR_VEC_V8F64:  return 8u;
        case PIR_VEC_V16I8:  case PIR_VEC_V16I16: case PIR_VEC_V16I32: case PIR_VEC_V16F32: return 16u;
        case PIR_VEC_V32I8:  case PIR_VEC_V32I16: return 32u;
        case PIR_VEC_V64I8:  return 64u;
        case PIR_VEC_NONE:   return 0u;
    }
    return 0u;
}

static inline uint16_t pir_vec_bits(PirVecType v) {
    switch (v) {
        case PIR_VEC_V8I8:  case PIR_VEC_V4I16: case PIR_VEC_V2I32: case PIR_VEC_V2F32:
            return 64u;
        case PIR_VEC_V16I8: case PIR_VEC_V8I16: case PIR_VEC_V4I32: case PIR_VEC_V2I64:
        case PIR_VEC_V4F32: case PIR_VEC_V2F64:
            return 128u;
        case PIR_VEC_V32I8: case PIR_VEC_V16I16: case PIR_VEC_V8I32: case PIR_VEC_V4I64:
        case PIR_VEC_V8F32: case PIR_VEC_V4F64:
            return 256u;
        case PIR_VEC_V64I8: case PIR_VEC_V32I16: case PIR_VEC_V16I32: case PIR_VEC_V8I64:
        case PIR_VEC_V16F32: case PIR_VEC_V8F64:
            return 512u;
        case PIR_VEC_NONE:
            return 0u;
    }
    return 0u;
}

static inline PirVecType pir_vec_mask_type(PirVecType v) {
    switch (v) {
        case PIR_VEC_V2F32:  return PIR_VEC_V2I32;
        case PIR_VEC_V4F32:  return PIR_VEC_V4I32;
        case PIR_VEC_V2F64:  return PIR_VEC_V2I64;
        case PIR_VEC_V8F32:  return PIR_VEC_V8I32;
        case PIR_VEC_V4F64:  return PIR_VEC_V4I64;
        case PIR_VEC_V16F32: return PIR_VEC_V16I32;
        case PIR_VEC_V8F64:  return PIR_VEC_V8I64;
        case PIR_VEC_V8I8:   case PIR_VEC_V4I16:  case PIR_VEC_V2I32:
        case PIR_VEC_V16I8:  case PIR_VEC_V8I16:  case PIR_VEC_V4I32:  case PIR_VEC_V2I64:
        case PIR_VEC_V32I8:  case PIR_VEC_V16I16: case PIR_VEC_V8I32:  case PIR_VEC_V4I64:
        case PIR_VEC_V64I8:  case PIR_VEC_V32I16: case PIR_VEC_V16I32: case PIR_VEC_V8I64:
            return v;
        case PIR_VEC_NONE:
            return PIR_VEC_NONE;
    }
    return PIR_VEC_NONE;
}

static inline bool pir_type_is_ssa(PirType t) {
    switch (t.kind) {
        case PIR_TYPE_SCALAR:
            return t.u.scalar != PIR_SCALAR_VOID && t.u.scalar != PIR_SCALAR_VALIST;
        case PIR_TYPE_VECTOR:
            return t.u.vec != PIR_VEC_NONE;
        case PIR_TYPE_NAMED_AGG:
            return false;
    }
    return false;
}

static inline bool pir_type_is_int(PirType t) {
    if (t.kind == PIR_TYPE_SCALAR) {
        return pir_scalar_is_int(t.u.scalar);
    }
    if (t.kind == PIR_TYPE_VECTOR) {
        return pir_scalar_is_int(pir_vec_elem_scalar(t.u.vec));
    }
    return false;
}

static inline bool pir_type_is_float(PirType t) {
    if (t.kind == PIR_TYPE_SCALAR) {
        return pir_scalar_is_float(t.u.scalar);
    }
    if (t.kind == PIR_TYPE_VECTOR) {
        return pir_scalar_is_float(pir_vec_elem_scalar(t.u.vec));
    }
    return false;
}

static inline uint32_t pir_type_bits(PirType t, uint8_t ptr_bytes) {
    switch (t.kind) {
        case PIR_TYPE_SCALAR:    return pir_scalar_bits(t.u.scalar, ptr_bytes);
        case PIR_TYPE_VECTOR:    return pir_vec_bits(t.u.vec);
        case PIR_TYPE_NAMED_AGG: return 0u;
    }
    return 0u;
}

static inline bool pir_op_is_terminator(PirOpcode op) {
    switch (op) {
        case PIR_OP_JMP:
        case PIR_OP_BR:
        case PIR_OP_SWITCH:
        case PIR_OP_INVOKE:
        case PIR_OP_INVOKE_INDIRECT:
        case PIR_OP_RESUME:
        case PIR_OP_RET:
        case PIR_OP_TAILCALL:
        case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            return true;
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
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_ALLOCA_PTR: case PIR_OP_ALLOCA_DYN:
        case PIR_OP_STACKSAVE: case PIR_OP_STACKRESTORE:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR: case PIR_OP_PTR_ADD:
        case PIR_OP_LOAD: case PIR_OP_STORE:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_STORE:
        case PIR_OP_ATOMIC_RMW: case PIR_OP_ATOMIC_CMPXCHG: case PIR_OP_FENCE:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_CALL: case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TRAP_IF:
        case PIR_OP_DBG_DECLARE: case PIR_OP_DBG_VALUE:
            return false;
    }
    return false;
}

static inline bool pir_op_is_cast(PirOpcode op) {
    switch (op) {
        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: case PIR_OP_SITOFP: case PIR_OP_UITOFP:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: case PIR_OP_ADDRSPACECAST:
            return true;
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
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_ALLOCA_PTR: case PIR_OP_ALLOCA_DYN:
        case PIR_OP_STACKSAVE: case PIR_OP_STACKRESTORE:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR: case PIR_OP_PTR_ADD:
        case PIR_OP_LOAD: case PIR_OP_STORE:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_STORE:
        case PIR_OP_ATOMIC_RMW: case PIR_OP_ATOMIC_CMPXCHG: case PIR_OP_FENCE:
        case PIR_OP_VA_START: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_CALL: case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TRAP_IF:
        case PIR_OP_DBG_DECLARE: case PIR_OP_DBG_VALUE:
        case PIR_OP_JMP: case PIR_OP_BR: case PIR_OP_SWITCH:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
        case PIR_OP_RET: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_TRAP: case PIR_OP_UNREACHABLE:
            return false;
    }
    return false;
}

static inline bool pir_is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline int64_t pir_trunc_ptr_offset(int64_t delta, uint32_t ptr_bytes) {
    if (ptr_bytes == 2u) return (int64_t)(int16_t)(uint16_t)delta;
    if (ptr_bytes == 4u) return (int64_t)(int32_t)(uint32_t)delta;
    return delta;
}

static inline bool pir_gitem_is_ptr(const PirGlobalItem *it) {
    return it->kind == PIR_GITEM_RELOC ||
           (it->kind == PIR_GITEM_INT && it->item_scalar == PIR_SCALAR_PTR);
}

static inline const char *pir_scalar_type_name(PirScalarType s) {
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

static inline const char *pir_vec_type_name(PirVecType v) {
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

static inline bool pir_global_is_all_zero(const PirGlobal *g) {
    if (g->is_zeroinit || g->item_count == 0u) {
        return true;
    }
    PirScalarType g_sc = PIR_SCALAR_VOID;
    if (g->has_type) {
        if (g->type.kind == PIR_TYPE_SCALAR) {
            g_sc = g->type.u.scalar;
        } else if (g->type.kind == PIR_TYPE_VECTOR) {
            g_sc = pir_vec_elem_scalar(g->type.u.vec);
        }
    }
    bool is_fp = pir_scalar_is_float(g_sc);
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *gi = &g->items[k];
        switch (gi->kind) {
            case PIR_GITEM_ZERO:
                break;
            case PIR_GITEM_INT: {
                bool item_fp = is_fp || pir_scalar_is_float(gi->item_scalar);
                if (gi->int_lo != 0u || gi->int_hi != 0u) return false;
                if (item_fp && gi->int_neg) return false;
                break;
            }
            case PIR_GITEM_FLOAT: {
                PirScalarType fsc = (gi->item_scalar != PIR_SCALAR_VOID) ? gi->item_scalar : g_sc;
                if (gi->float_bits != 0u ||
                    (fsc == PIR_SCALAR_F32 && gi->has_f32_bits && gi->float32_bits != 0u)) {
                    return false;
                }
                break;
            }
            case PIR_GITEM_BYTES:
                for (uint64_t bi = 0u; bi < gi->len; ++bi) {
                    if (gi->bytes[bi] != 0u) return false;
                }
                break;
            case PIR_GITEM_RELOC:
            case PIR_GITEM_REL32:
                return false;
        }
    }
    return true;
}

#endif /* PIR_IR_IR_H */
