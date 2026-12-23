/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Xtensa (32-bit Little-Endian, Call0 ABI, soft-float, dc232b / ESP32)
 * Unified Assembly (-S) & Direct ELF32 (-c) Emitter.
 *
 * Emits either canonical GNU/ESP-IDF Xtensa Call0 assembly or 24-bit LE
 * machine code directly into PirObj (EM_XTENSA = 94, ELF32 LE SHT_RELA,
 * e_flags = 0x300), placing each function's deduplicated 4-byte-aligned
 * backward literal pool directly before the 4-byte-aligned function entry
 * point (within the 256 KiB backward reach of l32r).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/xtensa/xtensa_common.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Xtensa ELF32 SHT_RELA relocation types (R_XTENSA_32 = 1 via PIR_REL_ABS32) */
#define R_XTENSA_SLOT0_OP       20u

/* Xtensa ELF header flags: EF_XTENSA_XT_INSN (0x100) | EF_XTENSA_XT_LIT (0x200) */
#define EF_XTENSA_DEFAULT       0x300u

/* Fixed 24-bit Xtensa Call0 instructions */
#define XT_INSN_ILL             0x000000u
#define XT_INSN_RET             0x000080u
#define XT_INSN_MEMW            0x0020C0u
#define XT_INSN_CALL0           0x000005u
#define XT_INSN_J               0x000006u

/* Conditional branch sub-opcodes (r field in op0=7 B<cc> format) */
#define XT_BR_EQ                1u
#define XT_BR_LT                2u
#define XT_BR_LTU               3u
#define XT_BR_NE                9u
#define XT_BR_GE                10u
#define XT_BR_GEU               11u

/* Zero-comparison branch sub-opcodes (m field in op0=6, n=1 B<cc>Z format) */
#define XT_BRZ_EQ               0u
#define XT_BRZ_NE               1u
#define XT_BRZ_LT               2u
#define XT_BRZ_GE               3u

/* Load/store sub-opcodes (r field in RRI8 format) */
#define XT_MEM_L8UI             0u
#define XT_MEM_L16UI            1u
#define XT_MEM_L32I             2u
#define XT_MEM_S8I              4u
#define XT_MEM_S16I             5u
#define XT_MEM_S32I             6u
#define XT_MEM_L16SI            9u

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} XtStrBuf;

typedef struct {
    uint8_t *data;
    uint64_t len;
    uint64_t cap;
} XtByteBuf;

typedef enum {
    XT_LIT_CONST = 0,
    XT_LIT_SYM,
} XtLitKind;

typedef struct {
    XtLitKind kind;
    uint32_t  val;
    uint32_t  sym_idx;
    int64_t   addend;
    char     *expr; /* ASM mode only */
} XtLitEntry;

typedef struct {
    uint64_t body_pos;
    uint32_t lit_id;
    uint32_t rt;
} XtLitRef;

typedef enum {
    XT_FIX_J = 0,
    XT_FIX_BCC,
    XT_FIX_BCCZ,
} XtFixKind;

typedef struct {
    XtFixKind kind;
    uint64_t  body_pos;
    uint32_t  target_b;
} XtFixup;

typedef struct {
    uint64_t body_pos;
    uint32_t sym_idx;
    uint32_t elf_r_type;
    int64_t  addend;
} XtBodyReloc;

typedef struct {
    PirAsmBaseCtx   base; /* MUST be first: pir_backend_emit_asm casts em.ctx to PirAsmBaseCtx* */
    PirObj         *obj;  /* non-NULL in ELF32 mode; NULL in ASM mode */
    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    uint32_t        local_lbl_seq;
    const uint32_t *blk_redir;
    bool            direct_bcc;
    bool            direct_bccz;

    XtStrBuf        asm_body;
    XtByteBuf       bin_body;

    XtLitEntry     *lits;
    uint32_t        lit_len;
    uint32_t        lit_cap;

    XtLitRef       *lit_refs;
    uint32_t        lit_ref_len;
    uint32_t        lit_ref_cap;

    XtFixup        *fixups;
    uint32_t        fix_len;
    uint32_t        fix_cap;

    XtBodyReloc    *relocs;
    uint32_t        reloc_len;
    uint32_t        reloc_cap;

    uint32_t       *jt_syms;
    uint32_t        jt_count;
} XtEmitCtx;

/* =========================================================================
 * Symbol Naming & String/Byte Buffer Helpers
 * ========================================================================= */

static bool xt_needs_sym_quote(const char *name) {
    if (!name || !name[0]) return true;
    if ((name[0] == 'a' || name[0] == 'A') && name[1] >= '0' && name[1] <= '9') {
        char *end = NULL;
        long n = strtol(name + 1, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 15) return true;
    }
    static const char *const RESERVED[] = { "sp", "sar", "ps" };
    return pir_asm_name_in_list(name, RESERVED, sizeof(RESERVED) / sizeof(RESERVED[0]), true);
}

static uint32_t rnum(MPReg r) {
    return (uint32_t)r & 15u;
}

static const char *gp_name(MPReg r) {
    static const char *const N[16] = {
        "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
        "a8", "a9", "a10", "a11", "a12", "a13", "a14", "a15"
    };
    return N[rnum(r)];
}

static uint32_t redir_blk(const XtEmitCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_sec_pos(const XtEmitCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void sb_append(XtStrBuf *sb, const char *s, size_t n) {
    if (sb->len + n + 1u > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * 2u : 1024u;
        while (ncap < sb->len + n + 1u) ncap *= 2u;
        char *nd = (char *)realloc(sb->data, ncap);
        if (!nd) abort();
        sb->data = nd;
        sb->cap  = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_printf(XtStrBuf *sb, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (r < 0) return;
    if ((size_t)r < sizeof(tmp)) {
        sb_append(sb, tmp, (size_t)r);
    } else {
        char *dyn = (char *)malloc((size_t)r + 1u);
        if (!dyn) abort();
        va_start(ap, fmt);
        vsnprintf(dyn, (size_t)r + 1u, fmt, ap);
        va_end(ap);
        sb_append(sb, dyn, (size_t)r);
        free(dyn);
    }
}

static void buf_reserve(XtByteBuf *b, uint64_t extra) {
    uint64_t need = b->len + extra;
    if (need <= b->cap) return;
    uint64_t nc = b->cap ? b->cap * 2u : 256u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, (size_t)nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

static void buf_u24(XtByteBuf *b, uint32_t w) {
    buf_reserve(b, 3u);
    b->data[b->len++] = (uint8_t)(w & 0xFFu);
    b->data[b->len++] = (uint8_t)((w >> 8u) & 0xFFu);
    b->data[b->len++] = (uint8_t)((w >> 16u) & 0xFFu);
}

static uint32_t buf_read_u24(const XtByteBuf *b, uint64_t pos) {
    const uint8_t *p = b->data + pos;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u);
}

static void buf_patch_u24(XtByteBuf *b, uint64_t pos, uint32_t w) {
    uint8_t *p = b->data + pos;
    p[0] = (uint8_t)(w & 0xFFu);
    p[1] = (uint8_t)((w >> 8u) & 0xFFu);
    p[2] = (uint8_t)((w >> 16u) & 0xFFu);
}

static uint32_t xt_rrr(uint32_t op2, uint32_t op1, uint32_t r, uint32_t s, uint32_t t) {
    return ((op2 & 15u) << 20u) | ((op1 & 15u) << 16u) |
           ((r & 15u) << 12u) | ((s & 15u) << 8u) | ((t & 15u) << 4u);
}

static uint32_t xt_rri8(uint32_t imm8, uint32_t r, uint32_t s, uint32_t t) {
    return ((imm8 & 0xFFu) << 16u) | ((r & 15u) << 12u) |
           ((s & 15u) << 8u) | ((t & 15u) << 4u) | 2u;
}

/* =========================================================================
 * Literal Pool, Fixup, and Relocation Recording
 * ========================================================================= */

static void free_literals(XtEmitCtx *ctx) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        free(ctx->lits[i].expr);
        ctx->lits[i].expr = NULL;
    }
    ctx->lit_len = 0u;
}

static uint32_t push_lit_slot(XtEmitCtx *ctx) {
    if (ctx->lit_len == ctx->lit_cap) {
        uint32_t nc = ctx->lit_cap ? ctx->lit_cap * 2u : 16u;
        XtLitEntry *nl = (XtLitEntry *)realloc(ctx->lits, (size_t)nc * sizeof(XtLitEntry));
        if (!nl) abort();
        ctx->lits    = nl;
        ctx->lit_cap = nc;
    }
    uint32_t id = ctx->lit_len++;
    memset(&ctx->lits[id], 0, sizeof(XtLitEntry));
    return id;
}

static uint32_t add_lit_expr(XtEmitCtx *ctx, const char *expr) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        if (ctx->lits[i].expr && strcmp(ctx->lits[i].expr, expr) == 0) return i;
    }
    uint32_t id = push_lit_slot(ctx);
    size_t n = strlen(expr);
    char *cp = (char *)malloc(n + 1u);
    if (!cp) abort();
    memcpy(cp, expr, n + 1u);
    ctx->lits[id].expr = cp;
    return id;
}

static uint32_t add_lit_const(XtEmitCtx *ctx, uint32_t val) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        if (ctx->lits[i].kind == XT_LIT_CONST && ctx->lits[i].val == val) return i;
    }
    uint32_t id = push_lit_slot(ctx);
    ctx->lits[id].kind = XT_LIT_CONST;
    ctx->lits[id].val  = val;
    return id;
}

static uint32_t add_lit_sym(XtEmitCtx *ctx, uint32_t sym_idx, int64_t addend) {
    for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
        if (ctx->lits[i].kind == XT_LIT_SYM &&
            ctx->lits[i].sym_idx == sym_idx &&
            ctx->lits[i].addend == addend) {
            return i;
        }
    }
    uint32_t id = push_lit_slot(ctx);
    ctx->lits[id].kind    = XT_LIT_SYM;
    ctx->lits[id].sym_idx = sym_idx;
    ctx->lits[id].addend  = addend;
    return id;
}

static void record_l32r_bin(XtEmitCtx *ctx, MPReg dst, uint32_t lit_id) {
    if (ctx->lit_ref_len == ctx->lit_ref_cap) {
        uint32_t nc = ctx->lit_ref_cap ? ctx->lit_ref_cap * 2u : 32u;
        XtLitRef *nr = (XtLitRef *)realloc(ctx->lit_refs, (size_t)nc * sizeof(XtLitRef));
        if (!nr) abort();
        ctx->lit_refs    = nr;
        ctx->lit_ref_cap = nc;
    }
    uint32_t rt = rnum(dst);
    XtLitRef *ref = &ctx->lit_refs[ctx->lit_ref_len++];
    ref->body_pos = ctx->bin_body.len;
    ref->lit_id   = lit_id;
    ref->rt       = rt;
    buf_u24(&ctx->bin_body, (rt << 4u) | 1u);
}

static void add_fixup(XtEmitCtx *ctx, XtFixKind kind, uint64_t body_pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        XtFixup *nf = (XtFixup *)realloc(ctx->fixups, (size_t)nc * sizeof(XtFixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    XtFixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->body_pos = body_pos;
    fx->target_b = target_b;
}

static void add_body_reloc(XtEmitCtx *ctx, uint64_t body_pos, uint32_t sym_idx,
                           uint32_t elf_r_type, int64_t addend) {
    if (ctx->reloc_len == ctx->reloc_cap) {
        uint32_t nc = ctx->reloc_cap ? ctx->reloc_cap * 2u : 16u;
        XtBodyReloc *nr = (XtBodyReloc *)realloc(ctx->relocs, (size_t)nc * sizeof(XtBodyReloc));
        if (!nr) abort();
        ctx->relocs    = nr;
        ctx->reloc_cap = nc;
    }
    XtBodyReloc *rl = &ctx->relocs[ctx->reloc_len++];
    rl->body_pos   = body_pos;
    rl->sym_idx    = sym_idx;
    rl->elf_r_type = elf_r_type;
    rl->addend     = addend;
}

/* =========================================================================
 * Dual-Mode Low-Level Xtensa Instruction Emitters (ASM + 24-bit Binary)
 * ========================================================================= */

static const char *br_mnem(uint32_t br_r) {
    switch (br_r) {
        case XT_BR_EQ:  return "beq";
        case XT_BR_NE:  return "bne";
        case XT_BR_LT:  return "blt";
        case XT_BR_GE:  return "bge";
        case XT_BR_LTU: return "bltu";
        case XT_BR_GEU: return "bgeu";
        default:        return "beq";
    }
}

static const char *brz_mnem(uint32_t br_m) {
    switch (br_m) {
        case XT_BRZ_EQ: return "beqz";
        case XT_BRZ_NE: return "bnez";
        case XT_BRZ_LT: return "bltz";
        case XT_BRZ_GE: return "bgez";
        default:        return "beqz";
    }
}

static void emit_l32r_expr_asm(XtEmitCtx *ctx, MPReg dst, const char *expr) {
    uint32_t id = add_lit_expr(ctx, expr);
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    sb_printf(&ctx->asm_body, "\tl32r %s, %sF%u_L%u\n", gp_name(dst), lp, ctx->cur_fn_idx, id);
}

static void emit_l32r_const(XtEmitCtx *ctx, MPReg dst, uint32_t val) {
    if (ctx->base.out) {
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%08" PRIx32, val);
        emit_l32r_expr_asm(ctx, dst, buf);
    } else {
        record_l32r_bin(ctx, dst, add_lit_const(ctx, val));
    }
}

static void emit_l32r_sym(XtEmitCtx *ctx, MPReg dst, const char *sname, int64_t off) {
    if (ctx->base.out) {
        char buf[512];
        if (xt_needs_sym_quote(sname)) {
            if (off > 0)      snprintf(buf, sizeof(buf), "\"%s\"+%" PRId64, sname, off);
            else if (off < 0) snprintf(buf, sizeof(buf), "\"%s\"%" PRId64, sname, off);
            else              snprintf(buf, sizeof(buf), "\"%s\"", sname);
        } else {
            if (off > 0)      snprintf(buf, sizeof(buf), "%s+%" PRId64, sname, off);
            else if (off < 0) snprintf(buf, sizeof(buf), "%s%" PRId64, sname, off);
            else              snprintf(buf, sizeof(buf), "%s", sname);
        }
        emit_l32r_expr_asm(ctx, dst, buf);
    } else {
        uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, sname, false);
        record_l32r_bin(ctx, dst, add_lit_sym(ctx, sym, off));
    }
}

static void emit_mov(XtEmitCtx *ctx, MPReg d, MPReg s) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\tmov %s, %s\n", gp_name(d), gp_name(s));
    } else {
        uint32_t rs = rnum(s);
        buf_u24(&ctx->bin_body, xt_rrr(2u, 0u, rnum(d), rs, rs));
    }
}

static void emit_rrr3(XtEmitCtx *ctx, const char *mn, uint32_t op2, uint32_t op1,
                      MPReg d, MPReg s, MPReg t) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\t%s %s, %s, %s\n", mn, gp_name(d), gp_name(s), gp_name(t));
    } else {
        buf_u24(&ctx->bin_body, xt_rrr(op2, op1, rnum(d), rnum(s), rnum(t)));
    }
}

static void emit_neg(XtEmitCtx *ctx, MPReg d, MPReg t) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\tneg %s, %s\n", gp_name(d), gp_name(t));
    } else {
        buf_u24(&ctx->bin_body, xt_rrr(6u, 0u, rnum(d), 0u, rnum(t)));
    }
}

static void emit_sar(XtEmitCtx *ctx, bool left, MPReg s) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\t%s %s\n", left ? "ssl" : "ssr", gp_name(s));
    } else {
        buf_u24(&ctx->bin_body, xt_rrr(4u, 0u, left ? 1u : 0u, rnum(s), 0u));
    }
}

static void emit_shv(XtEmitCtx *ctx, const char *mn, uint32_t op2, bool in_s, MPReg d, MPReg src) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\t%s %s, %s\n", mn, gp_name(d), gp_name(src));
    } else {
        buf_u24(&ctx->bin_body,
                xt_rrr(op2, 1u, rnum(d), in_s ? rnum(src) : 0u, in_s ? 0u : rnum(src)));
    }
}

static void emit_slli(XtEmitCtx *ctx, MPReg d, MPReg s, uint32_t sa) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\tslli %s, %s, %u\n", gp_name(d), gp_name(s), sa);
    } else {
        uint32_t e = 32u - sa;
        buf_u24(&ctx->bin_body, xt_rrr((e >> 4u) & 1u, 1u, rnum(d), rnum(s), e & 15u));
    }
}

static void emit_srli(XtEmitCtx *ctx, MPReg d, MPReg t, uint32_t sa) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\tsrli %s, %s, %u\n", gp_name(d), gp_name(t), sa);
    } else {
        buf_u24(&ctx->bin_body, xt_rrr(4u, 1u, rnum(d), sa & 15u, rnum(t)));
    }
}

static void emit_srai(XtEmitCtx *ctx, MPReg d, MPReg t, uint32_t sa) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\tsrai %s, %s, %u\n", gp_name(d), gp_name(t), sa);
    } else {
        buf_u24(&ctx->bin_body, xt_rrr(2u | ((sa >> 4u) & 1u), 1u, rnum(d), sa & 15u, rnum(t)));
    }
}

static void emit_extui(XtEmitCtx *ctx, MPReg d, MPReg t, uint32_t sa, uint32_t mk) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\textui %s, %s, %u, %u\n", gp_name(d), gp_name(t), sa, mk);
    } else {
        buf_u24(&ctx->bin_body,
                xt_rrr((mk - 1u) & 15u, 4u | ((sa >> 4u) & 1u), rnum(d), sa & 15u, rnum(t)));
    }
}

static void emit_movi(XtEmitCtx *ctx, MPReg t, int32_t imm12) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\tmovi %s, %" PRId32 "\n", gp_name(t), imm12);
    } else {
        uint32_t u = (uint32_t)imm12;
        buf_u24(&ctx->bin_body, xt_rri8(u & 0xFFu, 10u, (u >> 8u) & 15u, rnum(t)));
    }
}

static void emit_addi(XtEmitCtx *ctx, MPReg t, MPReg s, int32_t imm8) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\taddi %s, %s, %" PRId32 "\n", gp_name(t), gp_name(s), imm8);
    } else {
        buf_u24(&ctx->bin_body, xt_rri8((uint32_t)imm8 & 0xFFu, 12u, rnum(s), rnum(t)));
    }
}

static void emit_addmi(XtEmitCtx *ctx, MPReg t, MPReg s, int32_t imm16) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\taddmi %s, %s, %" PRId32 "\n", gp_name(t), gp_name(s), imm16);
    } else {
        buf_u24(&ctx->bin_body, xt_rri8(((uint32_t)imm16 >> 8u) & 0xFFu, 13u, rnum(s), rnum(t)));
    }
}

static void emit_ldst(XtEmitCtx *ctx, bool is_store, uint8_t width, bool is_signed,
                      MPReg reg, MPReg base, uint32_t disp) {
    const char *mn;
    uint32_t subop, sh;
    if (is_store) {
        if (width == 1u)      { mn = "s8i";  subop = XT_MEM_S8I;  sh = 0u; }
        else if (width == 2u) { mn = "s16i"; subop = XT_MEM_S16I; sh = 1u; }
        else                  { mn = "s32i"; subop = XT_MEM_S32I; sh = 2u; }
    } else {
        if (width == 1u) {
            mn = "l8ui"; subop = XT_MEM_L8UI; sh = 0u;
        } else if (width == 2u) {
            mn    = is_signed ? "l16si"      : "l16ui";
            subop = is_signed ? XT_MEM_L16SI : XT_MEM_L16UI;
            sh    = 1u;
        } else {
            mn = "l32i"; subop = XT_MEM_L32I; sh = 2u;
        }
    }
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\t%s %s, %s, %u\n", mn, gp_name(reg), gp_name(base), disp);
    } else {
        buf_u24(&ctx->bin_body, xt_rri8((disp >> sh) & 0xFFu, subop, rnum(base), rnum(reg)));
    }
}

static void emit_fixed(XtEmitCtx *ctx, const char *mn, uint32_t word) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\t%s\n", mn);
    } else {
        buf_u24(&ctx->bin_body, word);
    }
}

static void emit_reg_jmp(XtEmitCtx *ctx, const char *mn, uint32_t op_t, MPReg s) {
    if (ctx->base.out) {
        sb_printf(&ctx->asm_body, "\t%s %s\n", mn, gp_name(s));
    } else {
        buf_u24(&ctx->bin_body, (rnum(s) << 8u) | (op_t << 4u));
    }
}

static void emit_j_blk(XtEmitCtx *ctx, uint32_t target_b) {
    if (ctx->base.out) {
        const char *lp = pir_asm_lbl_pfx(ctx->base.target);
        sb_printf(&ctx->asm_body, "\tj %sF%u_B%u\n", lp, ctx->cur_fn_idx, target_b);
    } else {
        add_fixup(ctx, XT_FIX_J, ctx->bin_body.len, target_b);
        buf_u24(&ctx->bin_body, XT_INSN_J);
    }
}

static void emit_bcc_raw(XtEmitCtx *ctx, uint32_t br_r, MPReg s, MPReg t, int32_t imm8) {
    uint32_t w = (((uint32_t)imm8 & 0xFFu) << 16u) | ((br_r & 15u) << 12u)
               | (rnum(s) << 8u) | (rnum(t) << 4u) | 7u;
    buf_u24(&ctx->bin_body, w);
}

static void emit_bccz_raw(XtEmitCtx *ctx, uint32_t br_m, MPReg s, int32_t imm12) {
    uint32_t w = (((uint32_t)imm12 & 0xFFFu) << 12u) | (rnum(s) << 8u)
               | ((br_m & 3u) << 6u) | (1u << 4u) | 6u;
    buf_u24(&ctx->bin_body, w);
}

static void emit_bcc_blk(XtEmitCtx *ctx, uint32_t br_r, MPReg s, MPReg t, uint32_t target_b) {
    if (ctx->base.out) {
        const char *lp = pir_asm_lbl_pfx(ctx->base.target);
        sb_printf(&ctx->asm_body, "\t%s %s, %s, %sF%u_B%u\n",
                  br_mnem(br_r), gp_name(s), gp_name(t), lp, ctx->cur_fn_idx, target_b);
    } else {
        add_fixup(ctx, XT_FIX_BCC, ctx->bin_body.len, target_b);
        emit_bcc_raw(ctx, br_r, s, t, 0);
    }
}

static void emit_bccz_blk(XtEmitCtx *ctx, uint32_t br_m, MPReg s, uint32_t target_b) {
    if (ctx->base.out) {
        const char *lp = pir_asm_lbl_pfx(ctx->base.target);
        sb_printf(&ctx->asm_body, "\t%s %s, %sF%u_B%u\n",
                  brz_mnem(br_m), gp_name(s), lp, ctx->cur_fn_idx, target_b);
    } else {
        add_fixup(ctx, XT_FIX_BCCZ, ctx->bin_body.len, target_b);
        emit_bccz_raw(ctx, br_m, s, 0);
    }
}

static void emit_bcc_skip(XtEmitCtx *ctx, uint32_t br_r, MPReg s, MPReg t,
                          uint32_t skip_bytes, const char *tag, uint32_t seq) {
    if (ctx->base.out) {
        const char *lp = pir_asm_lbl_pfx(ctx->base.target);
        sb_printf(&ctx->asm_body, "\t%s %s, %s, %s%s_%u\n",
                  br_mnem(br_r), gp_name(s), gp_name(t), lp, tag, seq);
    } else {
        /* PC-relative target = (pc + 3 + skip_bytes) - (pc + 4) = skip_bytes - 1 */
        emit_bcc_raw(ctx, br_r, s, t, (int32_t)skip_bytes - 1);
    }
}

static void emit_bccz_skip(XtEmitCtx *ctx, uint32_t br_m, MPReg s,
                           uint32_t skip_bytes, const char *tag, uint32_t seq) {
    if (ctx->base.out) {
        const char *lp = pir_asm_lbl_pfx(ctx->base.target);
        sb_printf(&ctx->asm_body, "\t%s %s, %s%s_%u\n",
                  brz_mnem(br_m), gp_name(s), lp, tag, seq);
    } else {
        emit_bccz_raw(ctx, br_m, s, (int32_t)skip_bytes - 1);
    }
}

static void emit_local_lbl(XtEmitCtx *ctx, const char *tag, uint32_t seq) {
    if (ctx->base.out) {
        const char *lp = pir_asm_lbl_pfx(ctx->base.target);
        sb_printf(&ctx->asm_body, "%s%s_%u:\n", lp, tag, seq);
    }
}

/* =========================================================================
 * Compound Helpers
 * ========================================================================= */

static void emit_li32(XtEmitCtx *ctx, MPReg dst, uint32_t val) {
    int32_t s32 = (int32_t)val;
    if (s32 >= -2048 && s32 <= 2047) {
        emit_movi(ctx, dst, s32);
        return;
    }
    emit_l32r_const(ctx, dst, val);
}

static void emit_add_imm32(XtEmitCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) emit_mov(ctx, dst, src);
        return;
    }
    if (s32 >= -128 && s32 <= 127) {
        emit_addi(ctx, dst, src, s32);
        return;
    }
    if (s32 >= -32768 && s32 <= 32512 && ((uint32_t)s32 & 255u) == 0u) {
        emit_addmi(ctx, dst, src, s32);
        return;
    }
    if (s32 >= -32768 && s32 <= 32639) {
        int32_t hi = (int32_t)((uint32_t)(s32 + 128) & ~255u);
        int32_t lo = s32 - hi;
        if (hi >= -32768 && hi <= 32512 && lo >= -128 && lo <= 127) {
            emit_addmi(ctx, XT_ASM_TMP, src, hi);
            emit_addi(ctx, dst, XT_ASM_TMP, lo);
            return;
        }
    }
    emit_li32(ctx, XT_ASM_TMP, (uint32_t)s32);
    emit_rrr3(ctx, "add", 8u, 0u, dst, src, XT_ASM_TMP);
}

/* =========================================================================
 * Unified MIR Instruction Emission (All 43 Xtensa MIR Opcodes)
 * ========================================================================= */

static bool emit_inst(XtEmitCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit_mov(ctx, d, s);
            return true;
        }

        case MI_RV32_SYM_ADDR:
        case MI_RV32_TLS_ADDR:
            emit_l32r_sym(ctx, ins->ops[0].u.preg,
                          ins->ops[1].u.sym.name, ins->ops[1].u.sym.offset);
            return true;

        case MI_RV32_LD:
        case MI_RV32_ST: {
            bool is_store = (ins->op == MI_RV32_ST);
            MPReg reg = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool fits = (disp >= 0) &&
                        ((ins->width == 4u && disp <= 1020 && (disp & 3) == 0) ||
                         (ins->width == 2u && disp <= 510  && (disp & 1) == 0) ||
                         (ins->width == 1u && disp <= 255));
            if (fits) {
                emit_ldst(ctx, is_store, ins->width, ins->is_signed, reg, base, (uint32_t)disp);
            } else {
                emit_add_imm32(ctx, XT_ASM_TMP, base, disp);
                emit_ldst(ctx, is_store, ins->width, ins->is_signed, reg, XT_ASM_TMP, 0u);
            }
            if (!is_store && ins->width == 1u && ins->is_signed) {
                emit_slli(ctx, reg, reg, 24u);
                emit_srai(ctx, reg, reg, 24u);
            }
            return true;
        }

        case MI_RV32_ADD:
            emit_rrr3(ctx, "add", 8u, 0u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_ADDI:
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return true;

        case MI_RV32_SUB:
            emit_rrr3(ctx, "sub", 12u, 0u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_MUL:
            emit_rrr3(ctx, "mull", 8u, 2u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_DIV:
            emit_rrr3(ctx, "quos", 13u, 2u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_DIVU:
            emit_rrr3(ctx, "quou", 12u, 2u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_REM:
            emit_rrr3(ctx, "rems", 15u, 2u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_REMU:
            emit_rrr3(ctx, "remu", 14u, 2u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_AND:
            emit_rrr3(ctx, "and", 1u, 0u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_OR:
            emit_rrr3(ctx, "or", 2u, 0u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_XOR:
            emit_rrr3(ctx, "xor", 3u, 0u, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg);
            return true;

        case MI_RV32_ANDI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t mask = (uint32_t)ins->ops[2].u.imm;
            if (mask == 0u) {
                emit_movi(ctx, d, 0);
                return true;
            }
            if (mask == 0xFFFFFFFFu) {
                if (d != s) emit_mov(ctx, d, s);
                return true;
            }
            if (mask <= 0xFFFFu && (mask & (mask + 1u)) == 0u) {
                uint32_t k = 0u, m = mask;
                while (m != 0u) { k++; m >>= 1u; }
                emit_extui(ctx, d, s, 0u, k);
                return true;
            }
            emit_li32(ctx, XT_ASM_TMP, mask);
            emit_rrr3(ctx, "and", 1u, 0u, d, s, XT_ASM_TMP);
            return true;
        }

        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (imm == 0u) {
                if (d != s) emit_mov(ctx, d, s);
                return true;
            }
            emit_li32(ctx, XT_ASM_TMP, imm);
            if (ins->op == MI_RV32_ORI) emit_rrr3(ctx, "or", 2u, 0u, d, s, XT_ASM_TMP);
            else                        emit_rrr3(ctx, "xor", 3u, 0u, d, s, XT_ASM_TMP);
            return true;
        }

        case MI_RV32_SLL:
            emit_sar(ctx, true, ins->ops[2].u.preg);
            emit_shv(ctx, "sll", 10u, true, ins->ops[0].u.preg, ins->ops[1].u.preg);
            return true;

        case MI_RV32_SRL:
            emit_sar(ctx, false, ins->ops[2].u.preg);
            emit_shv(ctx, "srl", 9u, false, ins->ops[0].u.preg, ins->ops[1].u.preg);
            return true;

        case MI_RV32_SRA:
            emit_sar(ctx, false, ins->ops[2].u.preg);
            emit_shv(ctx, "sra", 11u, false, ins->ops[0].u.preg, ins->ops[1].u.preg);
            return true;

        case MI_RV32_SLLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) emit_mov(ctx, d, s);
            } else {
                emit_slli(ctx, d, s, sh);
            }
            return true;
        }

        case MI_RV32_SRLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->aux_id == 1u && sh != 0u) {
                /* 32-bit rotate right: (s >> sh) | (s << (32 - sh)), using a8 as tmp. */
                if (sh <= 15u) emit_srli(ctx, XT_ASM_TMP, s, sh);
                else           emit_extui(ctx, XT_ASM_TMP, s, sh, 32u - sh);
                emit_slli(ctx, d, s, 32u - sh);
                emit_rrr3(ctx, "or", 2u, 0u, d, d, XT_ASM_TMP);
                return true;
            }
            if (sh == 0u) {
                if (d != s) emit_mov(ctx, d, s);
            } else if (sh <= 15u) {
                emit_srli(ctx, d, s, sh);
            } else {
                emit_extui(ctx, d, s, sh, 32u - sh);
            }
            return true;
        }

        case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) emit_mov(ctx, d, s);
            } else {
                emit_srai(ctx, d, s, sh);
            }
            return true;
        }

        case MI_RV32_SLT:
        case MI_RV32_SLTU: {
            uint32_t seq = ctx->local_lbl_seq++;
            uint32_t br_r = (ins->op == MI_RV32_SLT) ? XT_BR_LT : XT_BR_LTU;
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            MPReg dst = (d != a && d != b) ? d : XT_ASM_TMP;
            emit_movi(ctx, dst, 1);
            emit_bcc_skip(ctx, br_r, a, b, 3u, "slt", seq);
            emit_movi(ctx, dst, 0);
            emit_local_lbl(ctx, "slt", seq);
            if (dst != d) emit_mov(ctx, d, dst);
            return true;
        }

        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ: {
            uint32_t seq = ctx->local_lbl_seq++;
            uint32_t br_m = (ins->op == MI_RV32_SEQZ) ? XT_BRZ_EQ : XT_BRZ_NE;
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            MPReg dst = (d != s) ? d : XT_ASM_TMP;
            emit_movi(ctx, dst, 1);
            emit_bccz_skip(ctx, br_m, s, 3u, "sz", seq);
            emit_movi(ctx, dst, 0);
            emit_local_lbl(ctx, "sz", seq);
            if (dst != d) emit_mov(ctx, d, dst);
            return true;
        }

        case MI_T2_SELECT: {
            MPReg d = ins->ops[0].u.preg;
            MPReg c = ins->ops[1].u.preg;
            MPReg t = ins->ops[2].u.preg;
            MPReg f = ins->ops[3].u.preg;
            bool inv = (ins->aux_id != 0u);
            const char *mn_pos = inv ? "moveqz" : "movnez";
            const char *mn_neg = inv ? "movnez" : "moveqz";
            uint32_t op_pos    = inv ? 8u : 9u;
            uint32_t op_neg    = inv ? 9u : 8u;
            if (t == f) {
                if (d != t) emit_mov(ctx, d, t);
            } else if (d == f && d != c) {
                emit_rrr3(ctx, mn_pos, op_pos, 3u, d, t, c);
            } else if (d == t && d != c) {
                emit_rrr3(ctx, mn_neg, op_neg, 3u, d, f, c);
            } else if (d != t && d != c) {
                emit_mov(ctx, d, f);
                emit_rrr3(ctx, mn_pos, op_pos, 3u, d, t, c);
            } else {
                emit_mov(ctx, XT_ASM_TMP, f);
                emit_rrr3(ctx, mn_pos, op_pos, 3u, XT_ASM_TMP, t, c);
                emit_mov(ctx, d, XT_ASM_TMP);
            }
            return true;
        }

        case MI_RV32_FENCE:
            emit_fixed(ctx, "memw", XT_INSN_MEMW);
            return true;

        case MI_RV32_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            emit_fixed(ctx, "memw", XT_INSN_MEMW);
            emit_ldst(ctx, false, ins->width, ins->is_signed, d, p, 0u);
            if (ins->width == 1u && ins->is_signed) {
                emit_slli(ctx, d, d, 24u);
                emit_srai(ctx, d, d, 24u);
            }
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: emit_mov(ctx, XT_ASM_TMP, v); break;
                case PIR_RMW_ADD:  emit_rrr3(ctx, "add", 8u, 0u, XT_ASM_TMP, d, v); break;
                case PIR_RMW_SUB:  emit_rrr3(ctx, "sub", 12u, 0u, XT_ASM_TMP, d, v); break;
                case PIR_RMW_AND:  emit_rrr3(ctx, "and", 1u, 0u, XT_ASM_TMP, d, v); break;
                case PIR_RMW_OR:   emit_rrr3(ctx, "or", 2u, 0u, XT_ASM_TMP, d, v); break;
                case PIR_RMW_XOR:  emit_rrr3(ctx, "xor", 3u, 0u, XT_ASM_TMP, d, v); break;
                case PIR_RMW_NAND:
                    emit_rrr3(ctx, "and", 1u, 0u, XT_ASM_TMP, d, v);
                    emit_neg(ctx, XT_ASM_TMP, XT_ASM_TMP);
                    emit_addi(ctx, XT_ASM_TMP, XT_ASM_TMP, -1);
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MAX_U: {
                    uint32_t seq = ctx->local_lbl_seq++;
                    uint32_t br_r = ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_S) ? XT_BR_LT
                                  : ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_U) ? XT_BR_LTU
                                  : ((PirRmwOp)ins->aux_id == PIR_RMW_MAX_S) ? XT_BR_GE : XT_BR_GEU;
                    emit_mov(ctx, XT_ASM_TMP, d);
                    emit_bcc_skip(ctx, br_r, d, v, 3u, "rmw", seq);
                    emit_mov(ctx, XT_ASM_TMP, v);
                    emit_local_lbl(ctx, "rmw", seq);
                    break;
                }
            }
            emit_ldst(ctx, true, ins->width, false, XT_ASM_TMP, p, 0u);
            emit_fixed(ctx, "memw", XT_INSN_MEMW);
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            uint32_t seq = ctx->local_lbl_seq++;
            emit_fixed(ctx, "memw", XT_INSN_MEMW);
            emit_ldst(ctx, false, ins->width, false, d_old, p, 0u);
            emit_movi(ctx, d_ok, 0);
            emit_bcc_skip(ctx, XT_BR_NE, d_old, exp, 6u, "cas", seq);
            emit_ldst(ctx, true, ins->width, false, des, p, 0u);
            emit_movi(ctx, d_ok, 1);
            emit_local_lbl(ctx, "cas", seq);
            emit_fixed(ctx, "memw", XT_INSN_MEMW);
            return true;
        }

        case MI_RV32_J:
            emit_j_blk(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_RV32_BCC: {
            MCond cc = ins->ops[0].u.cond;
            uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
            bool lhs_z = (ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0);
            bool rhs_z = (ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0);

            if (lhs_z || rhs_z) {
                MPReg reg = rhs_z ? ins->ops[1].u.preg : ins->ops[2].u.preg;
                if (lhs_z && !rhs_z) {
                    /* Canonicalize (0 <cc> reg) to (reg <swapped_cc> 0). */
                    cc = pir_cond_swap(cc);
                }
                if (cc == MCOND_HI) cc = MCOND_NE;
                else if (cc == MCOND_LS) cc = MCOND_EQ;
                else if (cc == MCOND_CC) return true; /* reg <u 0 is always false */
                else if (cc == MCOND_CS) {            /* reg >=u 0 is always true */
                    emit_j_blk(ctx, tb);
                    return true;
                }

                bool has_z = false;
                uint32_t dir_z = 0u, inv_z = 0u;
                switch (cc) {
                    case MCOND_EQ: dir_z = XT_BRZ_EQ; inv_z = XT_BRZ_NE; has_z = true; break;
                    case MCOND_NE: dir_z = XT_BRZ_NE; inv_z = XT_BRZ_EQ; has_z = true; break;
                    case MCOND_LT: dir_z = XT_BRZ_LT; inv_z = XT_BRZ_GE; has_z = true; break;
                    case MCOND_GE: dir_z = XT_BRZ_GE; inv_z = XT_BRZ_LT; has_z = true; break;
                    case MCOND_GT:
                    case MCOND_LE:
                    case MCOND_CC: case MCOND_CS: case MCOND_HI: case MCOND_LS:
                    case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                    case MCOND_P:  case MCOND_NP:
                        break;
                }
                if (has_z) {
                    if (ctx->direct_bccz) {
                        emit_bccz_blk(ctx, dir_z, reg, tb);
                    } else {
                        uint32_t seq = ctx->local_lbl_seq++;
                        emit_bccz_skip(ctx, inv_z, reg, 3u, "br", seq);
                        emit_j_blk(ctx, tb);
                        emit_local_lbl(ctx, "br", seq);
                    }
                    return true;
                }
                /* MCOND_GT (reg >s 0 => 0 <s reg) / MCOND_LE (reg <=s 0 => 0 >=s reg). */
                emit_movi(ctx, XT_ASM_TMP, 0);
                uint32_t d_op = (cc == MCOND_GT) ? XT_BR_LT : XT_BR_GE;
                uint32_t i_op = (cc == MCOND_GT) ? XT_BR_GE : XT_BR_LT;
                if (ctx->direct_bcc) {
                    emit_bcc_blk(ctx, d_op, XT_ASM_TMP, reg, tb);
                } else {
                    uint32_t seq = ctx->local_lbl_seq++;
                    emit_bcc_skip(ctx, i_op, XT_ASM_TMP, reg, 3u, "br", seq);
                    emit_j_blk(ctx, tb);
                    emit_local_lbl(ctx, "br", seq);
                }
                return true;
            }

            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            uint32_t dir_op = XT_BR_EQ;
            uint32_t inv_op = XT_BR_NE;
            MPReg lhs = a, rhs = b;
            switch (cc) {
                case MCOND_EQ: dir_op = XT_BR_EQ;  inv_op = XT_BR_NE;  break;
                case MCOND_NE: dir_op = XT_BR_NE;  inv_op = XT_BR_EQ;  break;
                case MCOND_LT: dir_op = XT_BR_LT;  inv_op = XT_BR_GE;  break;
                case MCOND_GE: dir_op = XT_BR_GE;  inv_op = XT_BR_LT;  break;
                case MCOND_GT: dir_op = XT_BR_LT;  inv_op = XT_BR_GE;  lhs = b; rhs = a; break;
                case MCOND_LE: dir_op = XT_BR_GE;  inv_op = XT_BR_LT;  lhs = b; rhs = a; break;
                case MCOND_CC: dir_op = XT_BR_LTU; inv_op = XT_BR_GEU; break;
                case MCOND_CS: dir_op = XT_BR_GEU; inv_op = XT_BR_LTU; break;
                case MCOND_HI: dir_op = XT_BR_LTU; inv_op = XT_BR_GEU; lhs = b; rhs = a; break;
                case MCOND_LS: dir_op = XT_BR_GEU; inv_op = XT_BR_LTU; lhs = b; rhs = a; break;
                case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
                case MCOND_P:  case MCOND_NP:
                    dir_op = XT_BR_EQ; inv_op = XT_BR_NE; break;
            }
            if (ctx->direct_bcc) {
                emit_bcc_blk(ctx, dir_op, lhs, rhs, tb);
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                emit_bcc_skip(ctx, inv_op, lhs, rhs, 3u, "br", seq);
                emit_j_blk(ctx, tb);
                emit_local_lbl(ctx, "br", seq);
            }
            return true;
        }

        case MI_RV32_CALL: {
            const char *sname = ins->ops[0].u.sym.name;
            if (ctx->base.out) {
                if (xt_needs_sym_quote(sname)) {
                    sb_printf(&ctx->asm_body, "\tcall0 \"%s\"\n", sname);
                } else {
                    sb_printf(&ctx->asm_body, "\tcall0 %s\n", sname);
                }
            } else {
                uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, sname, false);
                add_body_reloc(ctx, ctx->bin_body.len, sym,
                               R_XTENSA_SLOT0_OP, ins->ops[0].u.sym.offset);
                buf_u24(&ctx->bin_body, XT_INSN_CALL0);
            }
            return true;
        }

        case MI_RV32_CALL_IND:
            emit_reg_jmp(ctx, "callx0", 12u, ins->ops[0].u.preg);
            return true;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            MPReg t1  = (idx == XT_SCRATCH_GP0) ? XT_SCRATCH_GP1 : XT_SCRATCH_GP0;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            uint32_t seq = ctx->local_lbl_seq++;

            emit_li32(ctx, XT_ASM_TMP, jt->num_entries);
            emit_bcc_skip(ctx, XT_BR_LTU, idx, XT_ASM_TMP, 3u, "sw", seq);
            emit_j_blk(ctx, def_b);
            emit_local_lbl(ctx, "sw", seq);
            emit_slli(ctx, t1, idx, 2u);
            if (ctx->base.out) {
                const char *lp = pir_asm_lbl_pfx(ctx->base.target);
                char jt_lbl[64];
                snprintf(jt_lbl, sizeof(jt_lbl), "%sF%u_JT%u", lp, mf->fn_index, jtid);
                emit_l32r_expr_asm(ctx, XT_ASM_TMP, jt_lbl);
                emit_rrr3(ctx, "add", 8u, 0u, XT_ASM_TMP, XT_ASM_TMP, t1);
                emit_ldst(ctx, false, 4u, false, XT_ASM_TMP, XT_ASM_TMP, 0u);
                emit_reg_jmp(ctx, "jx", 10u, XT_ASM_TMP);
                sb_printf(&ctx->asm_body, "\t.p2align 2\n%s:\n", jt_lbl);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    sb_printf(&ctx->asm_body, "\t.word %sF%u_B%u\n",
                              lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
                }
            } else {
                record_l32r_bin(ctx, XT_ASM_TMP, add_lit_sym(ctx, ctx->jt_syms[jtid], 0));
                emit_rrr3(ctx, "add", 8u, 0u, XT_ASM_TMP, XT_ASM_TMP, t1);
                emit_ldst(ctx, false, 4u, false, XT_ASM_TMP, XT_ASM_TMP, 0u);
                emit_reg_jmp(ctx, "jx", 10u, XT_ASM_TMP);
            }
            return true;
        }

        case MI_RV32_RET:
            emit_fixed(ctx, "ret", XT_INSN_RET);
            return true;

        case MI_RV32_UNIMP:
            emit_fixed(ctx, "ill", XT_INSN_ILL);
            return true;

        default:
            if (ctx->base.out) pir_asm_unexpected_op("xtensa", ins->op);
            return false;
    }
}

/* =========================================================================
 * Function Layout, Fixup Resolution, and Emitter Vtable
 * ========================================================================= */

static void xt_free_buffers(XtEmitCtx *ctx) {
    free_literals(ctx);
    free(ctx->lits);
    free(ctx->asm_body.data);
    free(ctx->bin_body.data);
    free(ctx->lit_refs);
    free(ctx->fixups);
    free(ctx->relocs);
    ctx->lits          = NULL;
    ctx->lit_cap       = 0u;
    ctx->asm_body.data = NULL;
    ctx->asm_body.len  = 0u;
    ctx->asm_body.cap  = 0u;
    ctx->bin_body.data = NULL;
    ctx->bin_body.len  = 0u;
    ctx->bin_body.cap  = 0u;
    ctx->lit_refs      = NULL;
    ctx->lit_ref_len   = 0u;
    ctx->lit_ref_cap   = 0u;
    ctx->fixups        = NULL;
    ctx->fix_len       = 0u;
    ctx->fix_cap       = 0u;
    ctx->relocs        = NULL;
    ctx->reloc_len     = 0u;
    ctx->reloc_cap     = 0u;
}

static bool xt_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    XtEmitCtx *ctx = (XtEmitCtx *)em->ctx;
    ctx->obj->elf_flags     = EF_XTENSA_DEFAULT;
    ctx->obj->has_elf_flags = true;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool xt_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    XtEmitCtx *ctx = (XtEmitCtx *)em->ctx;
    const PirTargetSpec *target = ctx->base.target;
    const PirFunction *fn = mf->pir_fn;
    bool is_asm = (ctx->base.out != NULL);

    ctx->cur_fn_idx   = mf->fn_index;
    ctx->asm_body.len = 0u;
    ctx->bin_body.len = 0u;
    ctx->lit_ref_len  = 0u;
    ctx->fix_len      = 0u;
    ctx->reloc_len    = 0u;
    free_literals(ctx);

    if (!is_asm) {
        ctx->cur_sec  = pir_obj_begin_func_section(ctx->obj, fn, false, 1u);
        ctx->jt_count = mf->jtables.len;
        ctx->jt_syms  = ctx->jt_count ? (uint32_t *)calloc(ctx->jt_count, sizeof(uint32_t)) : NULL;
        if (ctx->jt_count && !ctx->jt_syms) abort();
        for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
            char jn[64];
            snprintf(jn, sizeof(jn), ".LF%u_JT%u", mf->fn_index, j);
            ctx->jt_syms[j] = pir_obj_find_or_add_sym(ctx->obj, jn, true);
        }
    }

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint64_t *blk_est = nb ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    uint64_t *blk_off = (!is_asm && nb) ? (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t)) : NULL;
    if (nb && (!blk_est || (!is_asm && !blk_off))) abort();

    uint64_t est_cur = xt_compute_blk_est(mf, blk_skip, is_asm, blk_est);
    const char *lp = is_asm ? pir_asm_lbl_pfx(target) : "";

    /* Pass 1: emit function body into temporary buffer while gathering literals & fixups. */
    bool ok = true;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (blk_skip[b]) continue;
        if (is_asm) {
            if (b > 0u) sb_printf(&ctx->asm_body, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        } else {
            blk_off[b] = ctx->bin_body.len;
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_b = b + 1u;
        while (next_b < nb && blk_skip[next_b]) next_b++;

        uint64_t ins_est = blk_est[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];

            /* Branch inversion & fallthrough elision for trailing BCC + J pair. */
            if (ins->op == MI_RV32_BCC && j + 2u == blk->insts.len &&
                blk->insts.data[j + 1u].op == MI_RV32_J) {
                const MInst *jmp = &blk->insts.data[j + 1u];
                uint32_t t_r = redir_blk(ctx, ins->ops[3].u.block_id);
                uint32_t f_r = redir_blk(ctx, jmp->ops[0].u.block_id);
                bool want_inv = (t_r == next_b) || (f_r != next_b && f_r <= b && t_r > b);
                if (want_inv && xt_is_rel_cond(ins->ops[0].u.cond)) {
                    MCond inv_cc = pir_asm_invert_cond(ins->ops[0].u.cond);
                    MInst inv_bcc = *ins;
                    inv_bcc.ops[0] = mop_cond(inv_cc);
                    inv_bcc.ops[3] = mop_block(f_r);
                    xt_branch_direct_flags(blk_est, nb, est_cur, ins_est, f_r,
                                           &ctx->direct_bcc, &ctx->direct_bccz);
                    ok = emit_inst(ctx, mf, &inv_bcc);
                    if (ok && t_r != next_b) {
                        emit_j_blk(ctx, t_r);
                    }
                    break;
                }
            }

            if (ins->op == MI_RV32_J && j + 1u == blk->insts.len) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_b) {
                    ins_est += xt_max_inst_bytes(mf, ins, is_asm);
                    continue;
                }
            }

            if (ins->op == MI_RV32_BCC) {
                uint32_t tb = redir_blk(ctx, ins->ops[3].u.block_id);
                xt_branch_direct_flags(blk_est, nb, est_cur, ins_est, tb,
                                       &ctx->direct_bcc, &ctx->direct_bccz);
            }

            ok = emit_inst(ctx, mf, ins);
            ins_est += xt_max_inst_bytes(mf, ins, is_asm);
        }
    }

    if (is_asm) {
        FILE *out = ctx->base.out;
        pir_asm_emit_section_directive(out, mod, target, fn->section,
                                       PIR_GSEG_DATA, false, false, true);
        if (ctx->lit_len > 0u) {
            fprintf(out, "\t.p2align 2\n\t.literal_position\n");
            for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
                fprintf(out, "\t.literal %sF%u_L%u, %s\n", lp, mf->fn_index, i, ctx->lits[i].expr);
            }
        }
        pir_asm_emit_linkage(out, target, fn->linkage, fn->name, xt_needs_sym_quote);
        fputs("\t.type ", out);
        pir_asm_emit_sym(out, target, fn->name, NULL, xt_needs_sym_quote);
        fputs(", @function\n", out);
        fprintf(out, "\t.p2align 2\n");
        pir_asm_emit_sym(out, target, fn->name, NULL, xt_needs_sym_quote);
        fputs(":\n", out);
        if (mod->dbg_recs.len > 0u) {
            fprintf(out, "%sfunc_begin%u:\n", lp, mf->fn_index);
        }
        fputs("\t.cfi_startproc\n", out);
        if (ctx->asm_body.len > 0u) {
            fwrite(ctx->asm_body.data, 1u, ctx->asm_body.len, out);
        }
        pir_asm_emit_func_epilogue(out, mod, target, mf, xt_needs_sym_quote);
        fputc('\n', out);
    } else if (ok) {
        /* Pass 2 (ELF32): validate & patch all l32r/branch fixups in bin_body BEFORE mutating obj. */
        uint64_t sec_pos  = cur_sec_pos(ctx);
        uint64_t lit_base = (sec_pos + 3u) & ~UINT64_C(3);
        uint64_t fn_start = lit_base + (uint64_t)ctx->lit_len * 4u;

        for (uint32_t i = 0u; i < ctx->lit_ref_len && ok; ++i) {
            const XtLitRef *ref = &ctx->lit_refs[i];
            uint64_t lit_off = lit_base + (uint64_t)ref->lit_id * 4u;
            uint64_t pc      = fn_start + ref->body_pos;
            uint64_t base    = (pc + 3u) & ~UINT64_C(3);
            int64_t  diff    = (int64_t)lit_off - (int64_t)base;
            if ((diff & 3) != 0 || diff >= 0 || diff < -262144) {
                fprintf(stderr, "xtensa_emit: l32r offset out of range (%" PRId64 ") in %s\n",
                        diff, fn->name ? fn->name : "<anon>");
                ok = false;
                break;
            }
            uint32_t imm16 = ((uint32_t)(int32_t)diff >> 2u) & 0xFFFFu;
            uint32_t w = (imm16 << 8u) | (ref->rt << 4u) | 1u;
            buf_patch_u24(&ctx->bin_body, ref->body_pos, w);
        }

        for (uint32_t i = 0u; i < ctx->fix_len && ok; ++i) {
            const XtFixup *fx = &ctx->fixups[i];
            if (fx->target_b >= nb) { ok = false; break; }
            int64_t diff = (int64_t)blk_off[fx->target_b] - (int64_t)(fx->body_pos + 4u);
            uint32_t w = buf_read_u24(&ctx->bin_body, fx->body_pos);
            if (fx->kind == XT_FIX_J) {
                if (diff < -131072 || diff > 131071) {
                    fprintf(stderr, "xtensa_emit: j displacement out of range (%" PRId64 ") in %s\n",
                            diff, fn->name ? fn->name : "<anon>");
                    ok = false;
                    break;
                }
                w = (w & 0x3Fu) | (((uint32_t)(int32_t)diff & 0x3FFFFu) << 6u);
            } else if (fx->kind == XT_FIX_BCC) {
                if (diff < -128 || diff > 127) {
                    fprintf(stderr, "xtensa_emit: b<cc> displacement out of range (%" PRId64 ") in %s\n",
                            diff, fn->name ? fn->name : "<anon>");
                    ok = false;
                    break;
                }
                w = (w & 0x00FFFFu) | (((uint32_t)(int32_t)diff & 0xFFu) << 16u);
            } else { /* XT_FIX_BCCZ */
                if (diff < -2048 || diff > 2047) {
                    fprintf(stderr, "xtensa_emit: b<cc>z displacement out of range (%" PRId64 ") in %s\n",
                            diff, fn->name ? fn->name : "<anon>");
                    ok = false;
                    break;
                }
                w = (w & 0x000FFFu) | (((uint32_t)(int32_t)diff & 0xFFFu) << 12u);
            }
            buf_patch_u24(&ctx->bin_body, fx->body_pos, w);
        }

        if (ok) {
            pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
            for (uint32_t i = 0u; i < ctx->lit_len; ++i) {
                const XtLitEntry *le = &ctx->lits[i];
                if (le->kind == XT_LIT_CONST) {
                    pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, le->val);
                } else {
                    uint64_t slot_off = cur_sec_pos(ctx);
                    pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, 0u);
                    pir_obj_add_reloc(ctx->obj, ctx->cur_sec, slot_off,
                                      le->sym_idx, PIR_REL_ABS32, le->addend);
                }
            }

            uint32_t fn_sym = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                                 fn_start, ctx->bin_body.len,
                                                 pir_obj_bind_from_linkage(fn->linkage),
                                                 PIR_SYM_FUNC);
            if (ctx->bin_body.len > 0u) {
                pir_obj_emit_bytes(ctx->obj, ctx->cur_sec, ctx->bin_body.data, ctx->bin_body.len);
            }
            for (uint32_t i = 0u; i < ctx->reloc_len; ++i) {
                const XtBodyReloc *rl = &ctx->relocs[i];
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fn_start + rl->body_pos,
                                      rl->sym_idx, rl->elf_r_type, rl->addend);
            }
            pir_obj_set_sym_size(ctx->obj, fn_sym, ctx->bin_body.len);

            if (ctx->jt_count > 0u) {
                char fn_lbl[64];
                snprintf(fn_lbl, sizeof(fn_lbl), ".Lfn%u", mf->fn_index);
                uint32_t fn_local_sym = pir_obj_define_sym(ctx->obj, fn_lbl, true, ctx->cur_sec,
                                                           fn_start, 0u,
                                                           PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
                uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
                for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
                    const MJTable *jt = &mf->jtables.data[j];
                    pir_obj_sec_align(ctx->obj, ro_sec, 4u);
                    uint64_t jt_off = ctx->obj->secs[ro_sec].len;
                    char jn[64];
                    snprintf(jn, sizeof(jn), ".LF%u_JT%u", mf->fn_index, j);
                    pir_obj_define_sym(ctx->obj, jn, true, ro_sec, jt_off,
                                       (uint64_t)jt->num_entries * 4u,
                                       PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint32_t tb = redir_blk(ctx, jt->targets[k]);
                        uint64_t entry_off = ctx->obj->secs[ro_sec].len;
                        pir_obj_emit_u32_le(ctx->obj, ro_sec, 0u);
                        pir_obj_add_reloc(ctx->obj, ro_sec, entry_off,
                                          fn_local_sym, PIR_REL_ABS32, (int64_t)blk_off[tb]);
                    }
                }
            }
        }
    }

    free_literals(ctx);
    free(blk_est);
    free(blk_off);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);

    if (!ok) {
        xt_free_buffers(ctx);
    }
    return ok;
}

static bool xt_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    XtEmitCtx *ctx = (XtEmitCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool xt_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                           const PirTargetSpec *target) {
    XtEmitCtx *ctx = (XtEmitCtx *)em->ctx;
    bool ok = ctx->base.out ? pir_asm_emit_module_footer(ctx->base.out, mod, target) : true;
    xt_free_buffers(ctx);
    return ok;
}

void pir_xtensa_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    XtEmitCtx *ctx = (XtEmitCtx *)calloc(1u, sizeof(XtEmitCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, xt_needs_sym_quote, xt_emit_function);
    ctx->base.header_prefix = "# Generated by pirc (Xtensa 32-bit LE Call0 ABI soft-float)\n";
    em->emit_module_footer  = xt_emit_footer;
}

void pir_xtensa_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    XtEmitCtx *ctx = (XtEmitCtx *)calloc(1u, sizeof(XtEmitCtx));
    if (!ctx) abort();
    ctx->base.target       = target;
    ctx->obj               = obj;
    em->ctx                = ctx;
    em->emit_module_header = xt_obj_emit_header;
    em->emit_function      = xt_emit_function;
    em->emit_globals       = xt_obj_emit_globals;
    em->emit_module_footer = xt_emit_footer;
}
