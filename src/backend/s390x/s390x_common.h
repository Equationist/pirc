/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared IBM s390x (SystemZ z13) inline helpers, O(1) symbol literal pool,
 * and declarative instruction tables for ISel, Frame, ASM, and ELF Encoder.
 */

#ifndef PIR_BACKEND_S390X_COMMON_H
#define PIR_BACKEND_S390X_COMMON_H

#include "backend/isel_common.h"
#include "backend/mir.h"
#include "common/symset.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline bool s390_fits_s16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static inline bool s390_fits_s20(int64_t v) {
    return v >= -524288 && v <= 524287;
}

static inline bool s390_fits_s32(int64_t v) {
    return v >= -2147483648LL && v <= 2147483647LL;
}

/* Match a non-zero contiguous bitmask ((1<<len)-1)<<tz for single-inst risbgn dst, src, i3, i4, 0. */
static inline bool s390_risbgn_and_mask(uint64_t u, uint32_t *out_i3, uint32_t *out_i4) {
    if (u == 0u || u == UINT64_MAX) return false;
    uint32_t tz = 0u;
    uint64_t v = u;
    while ((v & 1u) == 0u) { v >>= 1u; tz++; }
    if (v != UINT64_MAX && (v & (v + 1u)) != 0u) return false;
    uint32_t len = 0u;
    while (v != 0u) { v >>= 1u; len++; }
    uint32_t hi = tz + len - 1u;
    *out_i3 = 63u - hi;
    *out_i4 = (63u - tz) | 128u; /* bit 0 = zero unselected bits */
    return true;
}

static inline uint32_t s390_arr_es(MVecArr arr) {
    switch (arr) {
        case MARR_8B: case MARR_16B: case MARR_32B: case MARR_64B: return 0u;
        case MARR_4H: case MARR_8H:  case MARR_16H: case MARR_32H: return 1u;
        case MARR_2S: case MARR_4S:  case MARR_8S:  case MARR_16S: return 2u;
        case MARR_2D: case MARR_4D:  case MARR_8D:                 return 3u;
        case MARR_NONE:                                            return 2u;
    }
    return 2u;
}

static inline char s390_es_ch(uint32_t es) {
    static const char CH[4] = { 'b', 'h', 'f', 'g' };
    return CH[es & 3u];
}

static inline uint64_t s390_bswap64(uint64_t x) {
    return ((x & UINT64_C(0x00000000000000FF)) << 56u)
         | ((x & UINT64_C(0x000000000000FF00)) << 40u)
         | ((x & UINT64_C(0x0000000000FF0000)) << 24u)
         | ((x & UINT64_C(0x00000000FF000000)) << 8u)
         | ((x & UINT64_C(0x000000FF00000000)) >> 8u)
         | ((x & UINT64_C(0x0000FF0000000000)) >> 24u)
         | ((x & UINT64_C(0x00FF000000000000)) >> 40u)
         | ((x & UINT64_C(0xFF00000000000000)) >> 56u);
}

static inline bool s390_cond_is_unsigned(MCond c) {
    return c == MCOND_CC || c == MCOND_LS || c == MCOND_HI || c == MCOND_CS;
}

static inline uint32_t s390_int_mask(MCond c) {
    /* SystemZ CC masks: EQ=8, LT=4, GT=2, UN/OVF=1 */
    static const uint8_t M[16] = {
        [MCOND_EQ] = 8u,  [MCOND_NE] = 7u,  [MCOND_LT] = 4u,  [MCOND_CC] = 4u,
        [MCOND_LE] = 12u, [MCOND_LS] = 12u, [MCOND_GT] = 2u,  [MCOND_HI] = 2u,
        [MCOND_GE] = 10u, [MCOND_CS] = 10u
    };
    return ((unsigned)c < 16u && M[(unsigned)c]) ? (uint32_t)M[(unsigned)c] : 8u;
}

static inline uint32_t s390_fp_mask(MCond c, uint32_t unord) {
    /* SystemZ BFP compare CC masks: EQ=8, LT=4, GT=2, UN=1 */
    static const uint8_t M[16] = {
        [MCOND_EQ] = 8u, [MCOND_NE] = 6u, [MCOND_LT] = 4u,
        [MCOND_LE] = 12u, [MCOND_GT] = 2u, [MCOND_GE] = 10u
    };
    uint32_t m = ((unsigned)c < 16u && M[(unsigned)c]) ? (uint32_t)M[(unsigned)c] : 8u;
    if (unord != 0u) m |= 1u;
    return m;
}

/* =========================================================================
 * O(1) Deduplicating Symbol Literal Pool (Shared by ASM & ELF Encoder)
 * ========================================================================= */

typedef struct {
    const char *name;
    int64_t     offset;
    bool        is_tls;
    uint32_t    sym_idx;
} S390SymLit;

typedef struct {
    S390SymLit *data;
    uint32_t    len;
    uint32_t    cap;
    uint32_t   *htab;     /* open-addressing index table (idx + 1, 0 = empty), built for len > 16 */
    uint32_t    htab_cap;
    uint32_t    htab_len;
} S390SymPool;

static inline uint32_t s390_sym_lit_hash(const char *name, int64_t offset, bool is_tls) {
    uint32_t h = pir_fnv1a_str(name);
    uint64_t x = ((uint64_t)offset ^ ((uint64_t)(is_tls ? 1u : 0u) << 63u)) ^ (uint64_t)h;
    x ^= x >> 33u;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33u;
    return (uint32_t)x;
}

static inline void s390_sym_pool_rebuild(S390SymPool *sp) {
    uint32_t ncap = 64u;
    while (ncap < sp->len * 2u + 2u) ncap <<= 1u;
    uint32_t *ht = (uint32_t *)calloc((size_t)ncap, sizeof(uint32_t));
    if (!ht) abort();
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0u; i < sp->len; ++i) {
        uint32_t pos = s390_sym_lit_hash(sp->data[i].name, sp->data[i].offset,
                                         sp->data[i].is_tls) & mask;
        while (ht[pos] != 0u) pos = (pos + 1u) & mask;
        ht[pos] = i + 1u;
    }
    free(sp->htab);
    sp->htab     = ht;
    sp->htab_cap = ncap;
    sp->htab_len = sp->len;
}

static inline uint32_t s390_sym_pool_intern(S390SymPool *sp, const char *name,
                                            int64_t offset, bool is_tls, bool *out_is_new) {
    if (sp->len < sp->htab_len) sp->htab_len = 0u;
    uint32_t insert_slot = UINT32_MAX;
    if (sp->len > 16u) {
        if (sp->htab_len != sp->len || sp->htab_cap == 0u ||
            (sp->len + 1u) * 2u >= sp->htab_cap) {
            s390_sym_pool_rebuild(sp);
        }
        uint32_t mask = sp->htab_cap - 1u;
        uint32_t pos  = s390_sym_lit_hash(name, offset, is_tls) & mask;
        while (sp->htab[pos] != 0u) {
            uint32_t idx = sp->htab[pos] - 1u;
            if (sp->data[idx].is_tls == is_tls && sp->data[idx].offset == offset &&
                strcmp(sp->data[idx].name, name) == 0) {
                if (out_is_new) *out_is_new = false;
                return idx;
            }
            pos = (pos + 1u) & mask;
        }
        insert_slot = pos;
    } else {
        for (uint32_t i = 0u; i < sp->len; ++i) {
            if (sp->data[i].is_tls == is_tls && sp->data[i].offset == offset &&
                strcmp(sp->data[i].name, name) == 0) {
                if (out_is_new) *out_is_new = false;
                return i;
            }
        }
    }

    if (sp->len == sp->cap) {
        uint32_t nc = sp->cap ? sp->cap * 2u : 16u;
        S390SymLit *nd = (S390SymLit *)realloc(sp->data, (size_t)nc * sizeof(S390SymLit));
        if (!nd) abort();
        sp->data = nd;
        sp->cap  = nc;
    }
    uint32_t id = sp->len++;
    sp->data[id].name    = name;
    sp->data[id].offset  = offset;
    sp->data[id].is_tls  = is_tls;
    sp->data[id].sym_idx = 0u;
    if (insert_slot != UINT32_MAX) {
        sp->htab[insert_slot] = id + 1u;
        sp->htab_len          = sp->len;
    }
    if (out_is_new) *out_is_new = true;
    return id;
}

static inline void s390_sym_pool_free(S390SymPool *sp) {
    free(sp->data);
    free(sp->htab);
    sp->data     = NULL;
    sp->len      = 0u;
    sp->cap      = 0u;
    sp->htab     = NULL;
    sp->htab_cap = 0u;
    sp->htab_len = 0u;
}

/* =========================================================================
 * Declarative Scalar, FP, and z13 Vector Descriptor Tables
 * ========================================================================= */

typedef struct {
    const char *mn2;
    const char *mn3;
    uint16_t    op2;
    uint16_t    op3;
    bool        comm;
} S390AluDesc;

static inline const S390AluDesc *s390_alu_desc_by_idx(uint32_t idx) {
    static const S390AluDesc T[5] = {
        { "agr", "agrk", 0xB908u, 0xB9E8u, true  }, /* 0: ADD */
        { "sgr", "sgrk", 0xB909u, 0xB9E9u, false }, /* 1: SUB */
        { "ngr", "ngrk", 0xB980u, 0xB9E4u, true  }, /* 2: AND */
        { "ogr", "ogrk", 0xB981u, 0xB9E6u, true  }, /* 3: OR  */
        { "xgr", "xgrk", 0xB982u, 0xB9E7u, true  }, /* 4: XOR */
    };
    return (idx < 5u) ? &T[idx] : NULL;
}

static inline const S390AluDesc *s390_alu_desc(MOpcode op) {
    switch ((unsigned)op) {
        case MI_T2_ADD: return s390_alu_desc_by_idx(0u);
        case MI_T2_SUB: return s390_alu_desc_by_idx(1u);
        case MI_T2_AND: return s390_alu_desc_by_idx(2u);
        case MI_T2_OR:  return s390_alu_desc_by_idx(3u);
        case MI_T2_XOR: return s390_alu_desc_by_idx(4u);
        default:        return NULL;
    }
}

typedef struct {
    const char *mnem;
    uint8_t     op2;
} S390LoadDesc;

static inline S390LoadDesc s390_load_desc(uint8_t width, bool is_signed) {
    if (width == 1u) return is_signed ? (S390LoadDesc){ "lgb",  0x77u } : (S390LoadDesc){ "llgc", 0x90u };
    if (width == 2u) return is_signed ? (S390LoadDesc){ "lgh",  0x15u } : (S390LoadDesc){ "llgh", 0x91u };
    if (width == 4u) return is_signed ? (S390LoadDesc){ "lgf",  0x14u } : (S390LoadDesc){ "llgf", 0x16u };
    return (S390LoadDesc){ "lg", 0x04u };
}

typedef struct {
    const char *mn_rx;  /* NULL => always RXY */
    const char *mn_rxy;
    uint8_t     op_rx;
    uint8_t     op_rxy;
} S390StoreDesc;

static inline S390StoreDesc s390_store_desc(uint8_t width) {
    if (width == 1u) return (S390StoreDesc){ "stc", "stcy", 0x42u, 0x72u };
    if (width == 2u) return (S390StoreDesc){ "sth", "sthy", 0x40u, 0x70u };
    if (width == 4u) return (S390StoreDesc){ "st",  "sty",  0x50u, 0x50u };
    return (S390StoreDesc){ NULL, "stg", 0u, 0x24u };
}

typedef struct {
    const char *mnem;
    uint16_t    op;
} S390ExtDesc;

static inline S390ExtDesc s390_ext_desc(uint8_t width, bool is_signed) {
    if (width == 1u) return is_signed ? (S390ExtDesc){ "lgbr", 0xB906u } : (S390ExtDesc){ "llgcr", 0xB984u };
    if (width == 2u) return is_signed ? (S390ExtDesc){ "lghr", 0xB907u } : (S390ExtDesc){ "llghr", 0xB985u };
    if (width == 4u) return is_signed ? (S390ExtDesc){ "lgfr", 0xB914u } : (S390ExtDesc){ "llgfr", 0xB916u };
    return (S390ExtDesc){ NULL, 0u };
}

static inline S390LoadDesc s390_shift_desc(MOpcode op, uint32_t aux_id, uint8_t width) {
    if ((op == MI_T2_LSR || op == MI_T2_LSRI) && aux_id == 1u) {
        return (width == 4u) ? (S390LoadDesc){ "rll", 0x1Du } : (S390LoadDesc){ "rllg", 0x1Cu };
    }
    if (op == MI_T2_SHL || op == MI_T2_SHLI) return (S390LoadDesc){ "sllg", 0x0Du };
    if (op == MI_T2_LSR || op == MI_T2_LSRI) return (S390LoadDesc){ "srlg", 0x0Cu };
    return (S390LoadDesc){ "srag", 0x0Au };
}

typedef struct {
    const char *mn_s;
    const char *mn_d;
    uint16_t    op_s;
    uint16_t    op_d;
    const char *vmn_d;
    uint8_t     vop_d;
    bool        comm;
} S390FpBinDesc;

static inline const S390FpBinDesc *s390_fp_bin_desc(MOpcode op) {
    static const S390FpBinDesc T[4] = {
        { "aebr",  "adbr", 0xB30Au, 0xB31Au, "vfadb", 0xE3u, true  },
        { "sebr",  "sdbr", 0xB30Bu, 0xB31Bu, "vfsdb", 0xE2u, false },
        { "meebr", "mdbr", 0xB317u, 0xB31Cu, "vfmdb", 0xE7u, true  },
        { "debr",  "ddbr", 0xB30Du, 0xB31Du, "vfddb", 0xE5u, false },
    };
    switch ((unsigned)op) {
        case MI_T2_FADD: case MI_VEC_FADD: return &T[0];
        case MI_T2_FSUB: case MI_VEC_FSUB: return &T[1];
        case MI_T2_FMUL: case MI_VEC_FMUL: return &T[2];
        case MI_T2_FDIV: case MI_VEC_FDIV: return &T[3];
        default:                           return NULL;
    }
}

typedef struct {
    const char *mn_s;
    const char *mn_d;
    uint16_t    op_s;
    uint16_t    op_d;
} S390FpUnaryDesc;

static inline const S390FpUnaryDesc *s390_fp_unary_desc(MOpcode op) {
    static const S390FpUnaryDesc T[4] = {
        { "lcebr", "lcdbr", 0xB303u, 0xB313u },
        { "lpebr", "lpdbr", 0xB300u, 0xB310u },
        { "sqebr", "sqdbr", 0xB314u, 0xB315u },
        { "ledbr", "ldebr", 0xB344u, 0xB304u },
    };
    switch ((unsigned)op) {
        case MI_T2_FNEG:     return &T[0];
        case MI_T2_FABS:     return &T[1];
        case MI_T2_FSQRT:    return &T[2];
        case MI_T2_FCVT_F2F: return &T[3];
        default:             return NULL;
    }
}

typedef struct {
    const char *mnem;
    uint8_t     op2;
    bool        has_es;
} S390Vec3Desc;

static inline const S390Vec3Desc *s390_vec3_desc(MOpcode op) {
    static const S390Vec3Desc T[8] = {
        { "va",     0xF3u, true  },
        { "vs",     0xF7u, true  },
        { "vn",     0x68u, false },
        { "vo",     0x6Au, false },
        { "vx",     0x6Du, false },
        { "veslv",  0x70u, true  },
        { "vesrlv", 0x78u, true  },
        { "vesrav", 0x7Au, true  },
    };
    switch ((unsigned)op) {
        case MI_VEC_ADD: return &T[0];
        case MI_VEC_SUB: return &T[1];
        case MI_VEC_AND: return &T[2];
        case MI_VEC_OR:  return &T[3];
        case MI_VEC_XOR: return &T[4];
        case MI_VEC_SHL: return &T[5];
        case MI_VEC_SHR: return &T[6];
        case MI_VEC_SAR: return &T[7];
        default:         return NULL;
    }
}

typedef struct {
    const char *mnem;
    uint8_t     op2;
    bool        swap;
    bool        invert;
} S390VecIcmpDesc;

static inline S390VecIcmpDesc s390_vec_icmp_desc(MCond mc) {
    switch ((unsigned)mc) {
        case MCOND_EQ: return (S390VecIcmpDesc){ "vceq", 0xF8u, false, false };
        case MCOND_NE: return (S390VecIcmpDesc){ "vceq", 0xF8u, false, true  };
        case MCOND_GT: return (S390VecIcmpDesc){ "vch",  0xFBu, false, false };
        case MCOND_LT: return (S390VecIcmpDesc){ "vch",  0xFBu, true,  false };
        case MCOND_LE: return (S390VecIcmpDesc){ "vch",  0xFBu, false, true  };
        case MCOND_GE: return (S390VecIcmpDesc){ "vch",  0xFBu, true,  true  };
        case MCOND_HI: return (S390VecIcmpDesc){ "vchl", 0xF9u, false, false };
        case MCOND_CC: return (S390VecIcmpDesc){ "vchl", 0xF9u, true,  false };
        case MCOND_LS: return (S390VecIcmpDesc){ "vchl", 0xF9u, false, true  };
        case MCOND_CS: return (S390VecIcmpDesc){ "vchl", 0xF9u, true,  true  };
        default:       return (S390VecIcmpDesc){ "vceq", 0xF8u, false, false };
    }
}

typedef enum {
    S390_VFCMP_DIRECT = 0,
    S390_VFCMP_NOT,
    S390_VFCMP_OR_BOTH,
    S390_VFCMP_NOR_BOTH,
} S390VecFcmpMode;

typedef struct {
    S390VecFcmpMode mode;
    const char     *mnem;
    uint8_t         op2;
    bool            swap;
} S390VecFcmpDesc;

static inline S390VecFcmpDesc s390_vec_fcmp_desc(MCond mc, bool unord) {
    if (!unord) {
        switch ((unsigned)mc) {
            case MCOND_EQ: return (S390VecFcmpDesc){ S390_VFCMP_DIRECT,  "vfcedb",  0xE8u, false };
            case MCOND_GT: return (S390VecFcmpDesc){ S390_VFCMP_DIRECT,  "vfchdb",  0xEBu, false };
            case MCOND_GE: return (S390VecFcmpDesc){ S390_VFCMP_DIRECT,  "vfchedb", 0xEAu, false };
            case MCOND_LT: return (S390VecFcmpDesc){ S390_VFCMP_DIRECT,  "vfchdb",  0xEBu, true  };
            case MCOND_LE: return (S390VecFcmpDesc){ S390_VFCMP_DIRECT,  "vfchedb", 0xEAu, true  };
            case MCOND_NE: return (S390VecFcmpDesc){ S390_VFCMP_OR_BOTH, "vfchdb",  0xEBu, false };
            default:       return (S390VecFcmpDesc){ S390_VFCMP_DIRECT,  "vfcedb",  0xE8u, false };
        }
    }
    switch ((unsigned)mc) {
        case MCOND_NE: return (S390VecFcmpDesc){ S390_VFCMP_NOT,      "vfcedb",  0xE8u, false };
        case MCOND_LT: return (S390VecFcmpDesc){ S390_VFCMP_NOT,      "vfchedb", 0xEAu, false };
        case MCOND_LE: return (S390VecFcmpDesc){ S390_VFCMP_NOT,      "vfchdb",  0xEBu, false };
        case MCOND_GT: return (S390VecFcmpDesc){ S390_VFCMP_NOT,      "vfchedb", 0xEAu, true  };
        case MCOND_GE: return (S390VecFcmpDesc){ S390_VFCMP_NOT,      "vfchdb",  0xEBu, true  };
        case MCOND_EQ: return (S390VecFcmpDesc){ S390_VFCMP_NOR_BOTH, "vfchdb",  0xEBu, false };
        default:       return (S390VecFcmpDesc){ S390_VFCMP_NOT,      "vfcedb",  0xE8u, false };
    }
}

typedef enum {
    S390_VCVT_COMPLEX = 0,
    S390_VCVT_VRR_A,
    S390_VCVT_VRR_A_FP,
    S390_VCVT_VRR_C_DUP,
} S390VecCvtKind;

typedef struct {
    S390VecCvtKind kind;
    const char    *mnem;
    uint8_t        m;
    uint8_t        m5;
    uint8_t        op2;
} S390VecCvtDesc;

static inline const S390VecCvtDesc *s390_vec_cvt_desc(PirVecCvtKind ck) {
    static const S390VecCvtDesc TABLE[20] = {
        [PIR_VCVT_SEXT_B2H]   = { S390_VCVT_VRR_A,     "vuphb",  0u, 0u, 0xD7u },
        [PIR_VCVT_SEXT_H2W]   = { S390_VCVT_VRR_A,     "vuphh",  1u, 0u, 0xD7u },
        [PIR_VCVT_SEXT_W2D]   = { S390_VCVT_VRR_A,     "vuphf",  2u, 0u, 0xD7u },
        [PIR_VCVT_ZEXT_B2H]   = { S390_VCVT_VRR_A,     "vuplhb", 0u, 0u, 0xD5u },
        [PIR_VCVT_ZEXT_H2W]   = { S390_VCVT_VRR_A,     "vuplhh", 1u, 0u, 0xD5u },
        [PIR_VCVT_ZEXT_W2D]   = { S390_VCVT_VRR_A,     "vuplhf", 2u, 0u, 0xD5u },
        [PIR_VCVT_TRUNC_H2B]  = { S390_VCVT_VRR_C_DUP, "vpkh",   1u, 0u, 0x94u },
        [PIR_VCVT_TRUNC_W2H]  = { S390_VCVT_VRR_C_DUP, "vpkf",   2u, 0u, 0x94u },
        [PIR_VCVT_TRUNC_D2W]  = { S390_VCVT_VRR_C_DUP, "vpkg",   3u, 0u, 0x94u },
        [PIR_VCVT_SITOFP_D2D] = { S390_VCVT_VRR_A_FP,  "vcdgb",  3u, 0u, 0xC3u },
        [PIR_VCVT_UITOFP_D2D] = { S390_VCVT_VRR_A_FP,  "vcdlgb", 3u, 0u, 0xC1u },
        [PIR_VCVT_FPTOSI_D2D] = { S390_VCVT_VRR_A_FP,  "vcgdb",  3u, 5u, 0xC2u },
        [PIR_VCVT_FPTOUI_D2D] = { S390_VCVT_VRR_A_FP,  "vclgdb", 3u, 5u, 0xC0u },
    };
    return ((unsigned)ck < 20u) ? &TABLE[(unsigned)ck] : &TABLE[0];
}

static inline uint32_t s390_est_inst_bytes(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_VEC_FCMP:
        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV:
        case MI_VEC_FSQRT:
            return (ins->arr == MARR_4S || ins->arr == MARR_2S) ? 192u : 24u;
        case MI_VEC_FMA:
            return (ins->arr == MARR_4S || ins->arr == MARR_2S) ? 256u : 24u;
        case MI_T2_BITOP:
            return 64u;
        case MI_T2_FCVT_F2I:
            return 192u;
        case MI_T2_ADJ_SP:
            return 128u;
        case MI_VEC_CVT:
        case MI_VEC_SHUFFLE:
            return 96u;
        case MI_T2_PUSH:
        case MI_T2_DIV:
        case MI_VA_START:
            return 64u;
        case MI_T2_MUL:
            return (ins->aux_id == 1u || ins->aux_id == 2u) ? 64u : 24u;
        case MI_VEC_MUL:
            return (ins->arr == MARR_2D) ? 64u : 24u;
        case MI_T2_SYM_ADDR:
        case MI_T2_ATOMIC_RMW:
        case MI_T2_ATOMIC_CAS:
            return 48u;
        case MI_T2_CMPI_SET:
        case MI_T2_CMP_SELECT:
            return 32u;
        case MI_NOP:
            return 0u;
        default:
            return 24u;
    }
}

static inline uint64_t s390_est_func_bytes(const MFunc *mf, const bool *blk_skip) {
    uint64_t est = 0u;
    for (uint32_t bi = 0u; bi < mf->blocks.len; ++bi) {
        if (bi > 0u && blk_skip && blk_skip[bi]) continue;
        const MBlock *blk = &mf->blocks.data[bi];
        for (uint32_t ji = 0u; ji < blk->insts.len; ++ji) {
            est += (uint64_t)s390_est_inst_bytes(&blk->insts.data[ji]);
        }
    }
    return est;
}

#endif /* PIR_BACKEND_S390X_COMMON_H */
