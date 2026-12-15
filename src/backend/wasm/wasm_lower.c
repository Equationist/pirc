/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PIR LIR -> Structured WebAssembly IR Lowering (wasm32-unknown-unknown)
 *
 * Memory map (linear memory, 64 KiB pages):
 *   0x0000 .. 0x03FF : NULL guard region (unused)
 *   0x0400 .. data_end : Static globals (rodata, data, bss, tls, switch tables)
 *   data_end .. stack_top : Shadow stack (1 MiB default, downward growing)
 *
 * Wasm Global 0 ($__stack_pointer): mutable i32, initialized to stack_top.
 * Indirect function table (funcref): slot 0 = null, slots 1..K = address-taken funcs.
 *
 * Canonical sub-word invariant:
 *   All i8 and i16 SSA values live in Wasm i32 locals in zero-extended canonical
 *   form (0..0xFF and 0..0xFFFF). Signed ops sign-extend inputs via shift-left/sar
 *   and re-mask outputs.
 */

#include "backend/wasm/wasm_ir.h"
#include "lower/lower.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Module Lifecycle & Vector Helpers
 * ========================================================================= */

void wasm_module_destroy(WasmModule *wm) {
    if (!wm) return;
    for (uint32_t i = 0u; i < wm->type_count; ++i) {
        free(wm->types[i].params);
    }
    free(wm->types);
    free(wm->imports);
    free(wm->import_globals);
    free(wm->globals);
    for (uint32_t i = 0u; i < wm->func_count; ++i) {
        free(wm->funcs[i].locals);
        free(wm->funcs[i].insts);
    }
    free(wm->funcs);
    free(wm->exports);
    free(wm->table_funcs);
    for (uint32_t i = 0u; i < wm->data_seg_count; ++i) {
        free(wm->data_segs[i].bytes);
    }
    free(wm->data_segs);
    for (uint32_t i = 0u; i < wm->br_pool_count; ++i) {
        free(wm->br_pools[i]);
    }
    free(wm->br_pools);
    memset(wm, 0, sizeof(*wm));
}

static uint32_t align_up_u32(uint32_t v, uint32_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

static const char *strip_raw_prefix(const char *name) {
    if (name && name[0] == PIR_RAW_SYM_PREFIX) return name + 1;
    return name ? name : "";
}

static uint32_t *wasm_alloc_br_targets(WasmModule *wm, uint32_t count) {
    uint32_t *arr = (uint32_t *)calloc(count > 0u ? count : 1u, sizeof(uint32_t));
    if (!arr) abort();
    if (wm->br_pool_count == wm->br_pool_cap) {
        uint32_t ncap = wm->br_pool_cap ? (wm->br_pool_cap * 2u) : 16u;
        uint32_t **nd = (uint32_t **)realloc(wm->br_pools, (size_t)ncap * sizeof(uint32_t *));
        if (!nd) abort();
        wm->br_pools    = nd;
        wm->br_pool_cap = ncap;
    }
    wm->br_pools[wm->br_pool_count++] = arr;
    return arr;
}

static uint32_t wasm_intern_type(WasmModule *wm, const WasmValType *params,
                                 uint32_t param_count, bool has_result, WasmValType result) {
    for (uint32_t i = 0u; i < wm->type_count; ++i) {
        const WasmTypeSig *t = &wm->types[i];
        if (t->param_count == param_count && t->has_result == has_result &&
            (!has_result || t->result == result)) {
            bool same = true;
            for (uint32_t k = 0u; k < param_count; ++k) {
                if (t->params[k] != params[k]) { same = false; break; }
            }
            if (same) return i;
        }
    }
    if (wm->type_count == wm->type_cap) {
        uint32_t ncap = wm->type_cap ? (wm->type_cap * 2u) : 16u;
        WasmTypeSig *nd = (WasmTypeSig *)realloc(wm->types, (size_t)ncap * sizeof(WasmTypeSig));
        if (!nd) abort();
        wm->types    = nd;
        wm->type_cap = ncap;
    }
    uint32_t id = wm->type_count++;
    WasmTypeSig *dst = &wm->types[id];
    dst->param_count = param_count;
    dst->has_result  = has_result;
    dst->result      = result;
    if (param_count > 0u) {
        dst->params = (WasmValType *)malloc((size_t)param_count * sizeof(WasmValType));
        if (!dst->params) abort();
        memcpy(dst->params, params, (size_t)param_count * sizeof(WasmValType));
    } else {
        dst->params = NULL;
    }
    return id;
}

static uint32_t wasm_add_global_def(WasmModule *wm, const char *name, WasmValType vt,
                                    bool is_mutable, int32_t init_i32) {
    if (wm->global_count == wm->global_cap) {
        uint32_t ncap = wm->global_cap ? (wm->global_cap * 2u) : 16u;
        WasmGlobalDef *nd = (WasmGlobalDef *)realloc(wm->globals,
                                                     (size_t)ncap * sizeof(WasmGlobalDef));
        if (!nd) abort();
        wm->globals    = nd;
        wm->global_cap = ncap;
    }
    uint32_t didx = wm->global_count++;
    WasmGlobalDef *gd = &wm->globals[didx];
    gd->name       = name;
    gd->val_type   = vt;
    gd->is_mutable = is_mutable;
    gd->init_i32   = init_i32;
    gd->global_idx = wm->import_global_count + didx;
    return gd->global_idx;
}

static bool wasm_add_export(WasmModule *wm, PirDiag *diag, const char *name,
                            WasmExportKind kind, uint32_t index, uint32_t src_line) {
    const char *clean = strip_raw_prefix(name);
    for (uint32_t i = 0u; i < wm->export_count; ++i) {
        if (strcmp(wm->exports[i].name, clean) == 0) {
            if (wm->exports[i].kind == kind && wm->exports[i].index == index) {
                return true;
            }
            pir_diag_error(diag, src_line, 0u,
                           "wasm32: export name '%s' conflicts with existing export", clean);
            return false;
        }
    }
    if (wm->export_count == wm->export_cap) {
        uint32_t ncap = wm->export_cap ? (wm->export_cap * 2u) : 16u;
        WasmExport *nd = (WasmExport *)realloc(wm->exports, (size_t)ncap * sizeof(WasmExport));
        if (!nd) abort();
        wm->exports    = nd;
        wm->export_cap = ncap;
    }
    WasmExport *e = &wm->exports[wm->export_count++];
    e->name  = clean;
    e->kind  = kind;
    e->index = index;
    return true;
}

static void wasm_append_data(WasmModule *wm, uint32_t mem_offset, const uint8_t *bytes, uint32_t len) {
    if (len == 0u) return;
    /* Coalesce with previous data segment if contiguous or separated by <= 32 zero bytes. */
    if (wm->data_seg_count > 0u) {
        WasmDataSeg *prev = &wm->data_segs[wm->data_seg_count - 1u];
        uint32_t prev_end = prev->mem_offset + prev->len;
        if (mem_offset >= prev_end && (mem_offset - prev_end) <= 32u) {
            uint32_t gap = mem_offset - prev_end;
            uint32_t need = prev->len + gap + len;
            if (need > prev->cap) {
                uint32_t ncap = prev->cap ? prev->cap : 64u;
                while (ncap < need) ncap *= 2u;
                uint8_t *nb = (uint8_t *)realloc(prev->bytes, (size_t)ncap);
                if (!nb) abort();
                prev->bytes = nb;
                prev->cap   = ncap;
            }
            if (gap > 0u) memset(prev->bytes + prev->len, 0, gap);
            memcpy(prev->bytes + prev->len + gap, bytes, len);
            prev->len = need;
            return;
        }
    }
    if (wm->data_seg_count == wm->data_seg_cap) {
        uint32_t ncap = wm->data_seg_cap ? (wm->data_seg_cap * 2u) : 16u;
        WasmDataSeg *nd = (WasmDataSeg *)realloc(wm->data_segs, (size_t)ncap * sizeof(WasmDataSeg));
        if (!nd) abort();
        wm->data_segs    = nd;
        wm->data_seg_cap = ncap;
    }
    WasmDataSeg *seg = &wm->data_segs[wm->data_seg_count++];
    seg->mem_offset = mem_offset;
    seg->len        = len;
    seg->cap        = len > 64u ? len : 64u;
    seg->bytes      = (uint8_t *)malloc((size_t)seg->cap);
    if (!seg->bytes) abort();
    memcpy(seg->bytes, bytes, len);
}

static bool pir_type_to_wasm(PirType ty, WasmValType *out) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:
        case PIR_SCALAR_I16:
        case PIR_SCALAR_I32:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            *out = WASM_VAL_I32;
            return true;
        case PIR_SCALAR_I64:
            *out = WASM_VAL_I64;
            return true;
        case PIR_SCALAR_F32:
            *out = WASM_VAL_F32;
            return true;
        case PIR_SCALAR_F64:
            *out = WASM_VAL_F64;
            return true;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_F16:
            return false;
    }
    return false;
}

static unsigned pir_int_bits(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR) return 32u;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:   return 8u;
        case PIR_SCALAR_I16:  return 16u;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return 32u;
        case PIR_SCALAR_I64:  return 64u;
        case PIR_SCALAR_I128: return 128u;
        case PIR_SCALAR_F16:  return 16u;
        case PIR_SCALAR_F32:  return 32u;
        case PIR_SCALAR_F64:  return 64u;
        case PIR_SCALAR_VOID: return 0u;
    }
    return 32u;
}

/* =========================================================================
 * Module-Level Symbol Table & Layout State
 * ========================================================================= */

typedef struct {
    const PirModule     *mod;
    const PirTargetSpec *target;
    WasmModule          *wm;
    PirDiag             *diag;

    uint32_t *func_wasm_idx;    /* PirFuncId -> Wasm func index (UINT32_MAX if unmapped) */
    uint32_t *func_type_idx;    /* PirFuncId -> Wasm type index */
    uint32_t *func_table_slot;  /* PirFuncId -> 1-based funcref table slot (0 = none) */
    bool     *func_used;
    bool     *func_addr_taken;

    uint32_t *sig_type_idx;     /* PirSigId -> Wasm type index */
    uint32_t *global_addr;      /* PirGlobalId -> linear memory address (0 for weak undef / extern) */
    bool     *global_used;      /* PirGlobalId -> referenced by code, data, or exported alias */
    uint32_t *global_import_idx;/* PirGlobalId -> Wasm imported global index (UINT32_MAX if none) */
    uint32_t *global_wasm_idx;  /* PirGlobalId -> Wasm defined global index for export (UINT32_MAX if none) */
    uint32_t  mem_cursor;
} WasmLowerMod;

static const char *resolve_alias_name(const PirModule *mod, const char *name) {
    const char *cur = name;
    for (uint32_t depth = 0u; depth <= 16u && cur; ++depth) {
        const char *next = NULL;
        for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
            if (mod->aliases.data[i].name && strcmp(mod->aliases.data[i].name, cur) == 0) {
                next = mod->aliases.data[i].target;
                break;
            }
        }
        if (!next) break;
        cur = next;
    }
    return cur;
}

static uint32_t find_func_id_by_name(const PirModule *mod, const char *name) {
    const char *res = resolve_alias_name(mod, name);
    if (!res) return PIR_INVALID_ID;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (mod->funcs.data[i].name && strcmp(mod->funcs.data[i].name, res) == 0) {
            return i;
        }
    }
    return PIR_INVALID_ID;
}

static uint32_t find_global_id_by_name(const PirModule *mod, const char *name) {
    const char *res = resolve_alias_name(mod, name);
    if (!res) return PIR_INVALID_ID;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (mod->globals.data[i].name && strcmp(mod->globals.data[i].name, res) == 0) {
            return i;
        }
    }
    return PIR_INVALID_ID;
}

static const char *sym_operand_name(const PirModule *mod, const PirOperand *op) {
    if (op->u.sym.name) return op->u.sym.name;
    if (op->u.sym.is_func) {
        if (op->u.sym.id < mod->funcs.len) return mod->funcs.data[op->u.sym.id].name;
    } else {
        if (op->u.sym.id < mod->globals.len) return mod->globals.data[op->u.sym.id].name;
    }
    return NULL;
}

static bool resolve_static_sym_addr(const WasmLowerMod *lm, const char *name, int64_t offset,
                                    uint32_t src_line, uint32_t *out_addr) {
    uint32_t gi = name ? find_global_id_by_name(lm->mod, name) : PIR_INVALID_ID;
    if (gi != PIR_INVALID_ID) {
        const PirGlobal *tg = &lm->mod->globals.data[gi];
        if (lm->global_import_idx[gi] != UINT32_MAX ||
            (tg->linkage == PIR_LINK_EXTERN && !tg->is_weak_extern)) {
            pir_diag_error(lm->diag, src_line, 0u,
                           "wasm32: static data relocation cannot reference imported extern global '@%s'",
                           strip_raw_prefix(tg->name));
            return false;
        }
        *out_addr = lm->global_addr[gi] + (uint32_t)offset;
        return true;
    }
    uint32_t fi = name ? find_func_id_by_name(lm->mod, name) : PIR_INVALID_ID;
    if (fi != PIR_INVALID_ID) {
        *out_addr = lm->func_table_slot[fi] + (uint32_t)offset;
        return true;
    }
    *out_addr = (uint32_t)offset;
    return true;
}

static uint32_t wasm_compute_global_bytes(const PirModule *mod, const PirTargetSpec *target,
                                          const PirGlobal *g) {
    if (g->flat_size > 0u) return (uint32_t)g->flat_size;
    if (g->has_type) {
        PirTypeLayout ly = pir_type_layout(mod, target, g->type);
        return ly.size > 0u ? (uint32_t)ly.size : 1u;
    }
    uint64_t tot = 0u;
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *gi = &g->items[k];
        switch (gi->kind) {
            case PIR_GITEM_BYTES: tot += gi->len; break;
            case PIR_GITEM_ZERO:  tot += gi->len > 0u ? gi->len : 1u; break;
            case PIR_GITEM_INT:
                tot += (gi->item_scalar != PIR_SCALAR_VOID)
                       ? (pir_scalar_bits(gi->item_scalar, 4u) / 8u) : 1u;
                break;
            case PIR_GITEM_FLOAT:
                tot += (gi->item_scalar != PIR_SCALAR_VOID)
                       ? (pir_scalar_bits(gi->item_scalar, 4u) / 8u) : 8u;
                break;
            case PIR_GITEM_RELOC: tot += 4u; break;
            case PIR_GITEM_REL32: tot += 4u; break;
        }
    }
    return tot > 0u ? (uint32_t)tot : 1u;
}

static void buf_push_u8(uint8_t **buf, uint32_t *len, uint32_t *cap, uint8_t v) {
    if (*len == *cap) {
        uint32_t ncap = *cap ? (*cap * 2u) : 64u;
        uint8_t *nb = (uint8_t *)realloc(*buf, (size_t)ncap);
        if (!nb) abort();
        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = v;
}

static void buf_push_le(uint8_t **buf, uint32_t *len, uint32_t *cap, uint64_t v, uint32_t nbytes) {
    for (uint32_t i = 0u; i < nbytes; ++i) {
        buf_push_u8(buf, len, cap, (uint8_t)((v >> (i * 8u)) & 0xFFu));
    }
}

static void buf_push_zeros(uint8_t **buf, uint32_t *len, uint32_t *cap, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) buf_push_u8(buf, len, cap, 0u);
}

static bool serialize_scalar_item(const WasmLowerMod *lm, PirScalarType sc, uint32_t sz,
                                  const PirGlobalItem *gi, uint32_t src_line,
                                  uint8_t **buf, uint32_t *len, uint32_t *cap) {
    if (gi->kind == PIR_GITEM_INT) {
        if (pir_scalar_is_float(sc)) {
            buf_push_le(buf, len, cap, pir_gitem_float_bits(gi, sc), sz);
        } else if (sz == 16u) {
            uint64_t lo = gi->int_lo, hi = gi->int_hi;
            if (gi->int_neg) {
                lo = UINT64_C(0) - lo;
                hi = ~hi + (lo == 0u ? 1u : 0u);
            }
            buf_push_le(buf, len, cap, lo, 8u);
            buf_push_le(buf, len, cap, hi, 8u);
        } else {
            uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
            buf_push_le(buf, len, cap, x, sz);
        }
    } else if (gi->kind == PIR_GITEM_FLOAT) {
        buf_push_le(buf, len, cap, pir_gitem_float_bits(gi, sc), sz);
    } else if (gi->kind == PIR_GITEM_RELOC) {
        uint32_t a = 0u;
        if (!resolve_static_sym_addr(lm, gi->sym_name, gi->sym_offset, src_line, &a)) {
            return false;
        }
        buf_push_le(buf, len, cap, a, 4u);
    } else if (gi->kind == PIR_GITEM_ZERO) {
        buf_push_zeros(buf, len, cap, gi->len > 0u ? (uint32_t)gi->len : sz);
    }
    return true;
}

static bool serialize_global(const WasmLowerMod *lm, const PirGlobal *g, uint32_t addr) {
    if (pir_global_is_all_zero(g)) return true;
    uint8_t *buf = NULL;
    uint32_t len = 0u, cap = 0u;
    bool ok = true;
    if (g->has_type && g->type.kind == PIR_TYPE_VECTOR) {
        PirScalarType elem = pir_vec_elem_scalar(g->type.u.vec);
        uint32_t lanes = pir_vec_lanes(g->type.u.vec);
        uint32_t esz = pir_scalar_bits(elem, 4u) / 8u;
        for (uint32_t l = 0u; l < lanes; ++l) {
            if (l < g->item_count) {
                if (!serialize_scalar_item(lm, elem, esz, &g->items[l], g->src_line, &buf, &len, &cap)) {
                    ok = false;
                    break;
                }
            } else {
                buf_push_zeros(&buf, &len, &cap, esz);
            }
        }
    } else if (g->has_type && g->type.kind == PIR_TYPE_SCALAR && g->item_count == 1u) {
        PirTypeLayout ly = pir_type_layout(lm->mod, lm->target, g->type);
        ok = serialize_scalar_item(lm, g->type.u.scalar, (uint32_t)ly.size, &g->items[0],
                                   g->src_line, &buf, &len, &cap);
    } else {
        for (uint32_t k = 0u; k < g->item_count && ok; ++k) {
            const PirGlobalItem *gi = &g->items[k];
            switch (gi->kind) {
                case PIR_GITEM_BYTES:
                    for (uint64_t b = 0u; b < gi->len; ++b) {
                        buf_push_u8(&buf, &len, &cap, gi->bytes[b]);
                    }
                    break;
                case PIR_GITEM_ZERO:
                    buf_push_zeros(&buf, &len, &cap, gi->len > 0u ? (uint32_t)gi->len : 1u);
                    break;
                case PIR_GITEM_INT:
                    if (gi->item_scalar != PIR_SCALAR_VOID) {
                        uint32_t sz = pir_scalar_bits(gi->item_scalar, 4u) / 8u;
                        ok = serialize_scalar_item(lm, gi->item_scalar, sz, gi, g->src_line, &buf, &len, &cap);
                    } else {
                        uint8_t bv = (uint8_t)(gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo);
                        buf_push_u8(&buf, &len, &cap, bv);
                    }
                    break;
                case PIR_GITEM_FLOAT:
                    if (gi->item_scalar != PIR_SCALAR_VOID) {
                        uint32_t sz = pir_scalar_bits(gi->item_scalar, 4u) / 8u;
                        ok = serialize_scalar_item(lm, gi->item_scalar, sz, gi, g->src_line, &buf, &len, &cap);
                    } else {
                        buf_push_le(&buf, &len, &cap, gi->float_bits, 8u);
                    }
                    break;
                case PIR_GITEM_RELOC: {
                    uint32_t a = 0u;
                    ok = resolve_static_sym_addr(lm, gi->sym_name, gi->sym_offset, g->src_line, &a);
                    if (ok) buf_push_le(&buf, &len, &cap, a, 4u);
                    break;
                }
                case PIR_GITEM_REL32: {
                    uint32_t a = 0u, b = 0u;
                    ok = resolve_static_sym_addr(lm, gi->sym_name, gi->sym_offset, g->src_line, &a) &&
                         resolve_static_sym_addr(lm, gi->rel_base, 0, g->src_line, &b);
                    if (ok) buf_push_le(&buf, &len, &cap, (uint32_t)(a - b), 4u);
                    break;
                }
            }
        }
    }
    if (ok && len > 0u) {
        wasm_append_data(lm->wm, addr, buf, len);
    }
    free(buf);
    return ok;
}

static bool intern_pir_sig(WasmLowerMod *lm, const PirParamDecl *params, uint32_t param_count,
                           bool is_variadic, PirType ret_type, uint32_t *out_type_idx,
                           uint32_t src_line) {
    uint32_t wcount = param_count + (is_variadic ? 1u : 0u);
    WasmValType *wparams = wcount > 0u
                           ? (WasmValType *)malloc((size_t)wcount * sizeof(WasmValType))
                           : NULL;
    if (wcount > 0u && !wparams) abort();
    for (uint32_t i = 0u; i < param_count; ++i) {
        if (!pir_type_to_wasm(params[i].type, &wparams[i])) {
            free(wparams);
            pir_diag_error(lm->diag, src_line, 0u,
                           "wasm32: unsupported parameter type in signature");
            return false;
        }
    }
    if (is_variadic) {
        wparams[param_count] = WASM_VAL_I32; /* Trailing pointer to packed vararg buffer */
    }
    bool has_res = !pir_type_is_void(ret_type);
    WasmValType res = WASM_VAL_I32;
    if (has_res && !pir_type_to_wasm(ret_type, &res)) {
        free(wparams);
        pir_diag_error(lm->diag, src_line, 0u,
                       "wasm32: unsupported return type in signature");
        return false;
    }
    *out_type_idx = wasm_intern_type(lm->wm, wparams, wcount, has_res, res);
    free(wparams);
    return true;
}

/* =========================================================================
 * Per-Function Lowering Context & Emission Helpers
 * ========================================================================= */

typedef struct {
    WasmLowerMod      *lm;
    const PirFunction *fn;
    WasmFuncDef       *wf;
    uint32_t           param_local_count; /* fn->param_count + (is_variadic ? 1 : 0) */
    uint32_t          *val_local;         /* PirValueId -> Wasm local index */
    uint32_t          *alloca_off;        /* PirInstId -> static offset from fp_local (UINT32_MAX if dyn) */
    uint32_t           static_frame_size;
    bool               uses_shadow_stack;
    uint32_t           fp_local;          /* Base of static allocas */
    uint32_t           saved_sp_local;    /* Original $__stack_pointer to restore on ret */
    uint32_t           pc_local;          /* Block dispatch PC (when blocks.len > 1) */
    uint32_t           vararg_local;      /* Trailing i32 param for variadic functions */
    /* Lazily allocated typed scratch locals */
    uint32_t           tmp_i32[4];
    uint32_t           tmp_i64[4];
    uint32_t           tmp_f32[2];
    uint32_t           tmp_f64[2];
    uint32_t           dispatch_depth;    /* Current nesting depth relative to outer dispatch loop */
} WasmFuncCtx;

static uint32_t wf_alloc_local(WasmFuncCtx *fc, WasmValType vt) {
    WasmFuncDef *wf = fc->wf;
    if (wf->local_count == wf->local_cap) {
        uint32_t ncap = wf->local_cap ? (wf->local_cap * 2u) : 32u;
        WasmValType *nd = (WasmValType *)realloc(wf->locals, (size_t)ncap * sizeof(WasmValType));
        if (!nd) abort();
        wf->locals    = nd;
        wf->local_cap = ncap;
    }
    uint32_t idx = fc->param_local_count + wf->local_count;
    wf->locals[wf->local_count++] = vt;
    return idx;
}

static uint32_t wf_tmp_i32(WasmFuncCtx *fc, uint32_t slot) {
    if (fc->tmp_i32[slot] == UINT32_MAX) fc->tmp_i32[slot] = wf_alloc_local(fc, WASM_VAL_I32);
    return fc->tmp_i32[slot];
}

static uint32_t wf_tmp_i64(WasmFuncCtx *fc, uint32_t slot) {
    if (fc->tmp_i64[slot] == UINT32_MAX) fc->tmp_i64[slot] = wf_alloc_local(fc, WASM_VAL_I64);
    return fc->tmp_i64[slot];
}

static uint32_t wf_tmp_f32(WasmFuncCtx *fc, uint32_t slot) {
    if (fc->tmp_f32[slot] == UINT32_MAX) fc->tmp_f32[slot] = wf_alloc_local(fc, WASM_VAL_F32);
    return fc->tmp_f32[slot];
}

static uint32_t wf_tmp_f64(WasmFuncCtx *fc, uint32_t slot) {
    if (fc->tmp_f64[slot] == UINT32_MAX) fc->tmp_f64[slot] = wf_alloc_local(fc, WASM_VAL_F64);
    return fc->tmp_f64[slot];
}

static void emit_inst(WasmFuncCtx *fc, WasmInst wi) {
    WasmFuncDef *wf = fc->wf;
    if (wf->inst_count == wf->inst_cap) {
        uint32_t ncap = wf->inst_cap ? (wf->inst_cap * 2u) : 64u;
        WasmInst *nd = (WasmInst *)realloc(wf->insts, (size_t)ncap * sizeof(WasmInst));
        if (!nd) abort();
        wf->insts    = nd;
        wf->inst_cap = ncap;
    }
    wf->insts[wf->inst_count++] = wi;
}

static void emit_op(WasmFuncCtx *fc, WasmOp op) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op = op;
    emit_inst(fc, wi);
}

static void emit_u32(WasmFuncCtx *fc, WasmOp op, uint32_t u) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op      = op;
    wi.imm_u32 = u;
    emit_inst(fc, wi);
}

static void emit_i32_const(WasmFuncCtx *fc, int32_t v) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op      = WASM_OP_I32_CONST;
    wi.imm_i32 = v;
    emit_inst(fc, wi);
}

static void emit_i64_const(WasmFuncCtx *fc, uint64_t v) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op      = WASM_OP_I64_CONST;
    wi.imm_u64 = v;
    emit_inst(fc, wi);
}

static void emit_f32_const(WasmFuncCtx *fc, uint32_t bits) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op      = WASM_OP_F32_CONST;
    wi.imm_u32 = bits;
    emit_inst(fc, wi);
}

static void emit_f64_const(WasmFuncCtx *fc, uint64_t bits) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op      = WASM_OP_F64_CONST;
    wi.imm_u64 = bits;
    emit_inst(fc, wi);
}

static void emit_block_start(WasmFuncCtx *fc, WasmOp op, WasmBlockType bt) {
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op         = op;
    wi.block_type = bt;
    emit_inst(fc, wi);
}

static void emit_mem(WasmFuncCtx *fc, WasmOp op, uint32_t pir_align, uint32_t natural_bytes,
                     uint32_t offset) {
    uint32_t eff = pir_align > 0u ? pir_align : natural_bytes;
    if (eff > natural_bytes) eff = natural_bytes;
    uint32_t log2_al = 0u;
    while ((1u << (log2_al + 1u)) <= eff) log2_al++;
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op        = op;
    wi.mem_align = log2_al;
    wi.imm_u32   = offset;
    emit_inst(fc, wi);
}

static void emit_mask_subword(WasmFuncCtx *fc, unsigned bits) {
    if (bits == 8u) {
        emit_i32_const(fc, 0xFF);
        emit_op(fc, WASM_OP_I32_AND);
    } else if (bits == 16u) {
        emit_i32_const(fc, 0xFFFF);
        emit_op(fc, WASM_OP_I32_AND);
    }
}

static void emit_sext_subword_i32(WasmFuncCtx *fc, unsigned bits) {
    if (bits == 8u) {
        emit_i32_const(fc, 24);
        emit_op(fc, WASM_OP_I32_SHL);
        emit_i32_const(fc, 24);
        emit_op(fc, WASM_OP_I32_SHR_S);
    } else if (bits == 16u) {
        emit_i32_const(fc, 16);
        emit_op(fc, WASM_OP_I32_SHL);
        emit_i32_const(fc, 16);
        emit_op(fc, WASM_OP_I32_SHR_S);
    }
}

static void emit_load_typed(WasmFuncCtx *fc, PirType ty, uint32_t align, uint32_t offset) {
    if (ty.kind != PIR_TYPE_SCALAR) {
        emit_mem(fc, WASM_OP_I32_LOAD, align, 4u, offset);
        return;
    }
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:
            emit_mem(fc, WASM_OP_I32_LOAD8_U, align, 1u, offset);
            break;
        case PIR_SCALAR_I16:
            emit_mem(fc, WASM_OP_I32_LOAD16_U, align, 2u, offset);
            break;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            emit_mem(fc, WASM_OP_I32_LOAD, align, 4u, offset);
            break;
        case PIR_SCALAR_I64:
            emit_mem(fc, WASM_OP_I64_LOAD, align, 8u, offset);
            break;
        case PIR_SCALAR_F32:
            emit_mem(fc, WASM_OP_F32_LOAD, align, 4u, offset);
            break;
        case PIR_SCALAR_F64:
            emit_mem(fc, WASM_OP_F64_LOAD, align, 8u, offset);
            break;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_F16:
            emit_op(fc, WASM_OP_UNREACHABLE);
            break;
    }
}

static void emit_store_typed(WasmFuncCtx *fc, PirType ty, uint32_t align, uint32_t offset) {
    if (ty.kind != PIR_TYPE_SCALAR) {
        emit_mem(fc, WASM_OP_I32_STORE, align, 4u, offset);
        return;
    }
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:
            emit_mem(fc, WASM_OP_I32_STORE8, align, 1u, offset);
            break;
        case PIR_SCALAR_I16:
            emit_mem(fc, WASM_OP_I32_STORE16, align, 2u, offset);
            break;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            emit_mem(fc, WASM_OP_I32_STORE, align, 4u, offset);
            break;
        case PIR_SCALAR_I64:
            emit_mem(fc, WASM_OP_I64_STORE, align, 8u, offset);
            break;
        case PIR_SCALAR_F32:
            emit_mem(fc, WASM_OP_F32_STORE, align, 4u, offset);
            break;
        case PIR_SCALAR_F64:
            emit_mem(fc, WASM_OP_F64_STORE, align, 8u, offset);
            break;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_F16:
            emit_op(fc, WASM_OP_UNREACHABLE);
            break;
    }
}

static void emit_sym_addr(WasmFuncCtx *fc, const char *name, int64_t offset) {
    uint32_t gi = name ? find_global_id_by_name(fc->lm->mod, name) : PIR_INVALID_ID;
    if (gi != PIR_INVALID_ID) {
        uint32_t imp_idx = fc->lm->global_import_idx[gi];
        if (imp_idx != UINT32_MAX) {
            emit_u32(fc, WASM_OP_GLOBAL_GET, imp_idx);
            if (offset != 0) {
                emit_i32_const(fc, (int32_t)(uint32_t)offset);
                emit_op(fc, WASM_OP_I32_ADD);
            }
            return;
        }
        uint32_t addr = fc->lm->global_addr[gi] + (uint32_t)offset;
        emit_i32_const(fc, (int32_t)addr);
        return;
    }
    uint32_t fi = name ? find_func_id_by_name(fc->lm->mod, name) : PIR_INVALID_ID;
    if (fi != PIR_INVALID_ID) {
        uint32_t addr = fc->lm->func_table_slot[fi] + (uint32_t)offset;
        emit_i32_const(fc, (int32_t)addr);
        return;
    }
    emit_i32_const(fc, (int32_t)(uint32_t)offset);
}

static void emit_operand(WasmFuncCtx *fc, const PirOperand *op, PirType expected_ty) {
    PirType ty = (op->type.kind != PIR_TYPE_SCALAR || op->type.u.scalar != PIR_SCALAR_VOID)
                 ? op->type : expected_ty;
    switch (op->kind) {
        case PIR_OPER_VAL: {
            uint32_t loc = fc->val_local[op->u.val];
            emit_u32(fc, WASM_OP_LOCAL_GET, loc);
            break;
        }
        case PIR_OPER_IMM_INT: {
            uint64_t raw = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo)
                                                     : op->u.imm_int.lo;
            unsigned bits = pir_int_bits(ty);
            if (bits == 64u) {
                emit_i64_const(fc, raw);
            } else if (bits == 8u) {
                emit_i32_const(fc, (int32_t)(raw & 0xFFu));
            } else if (bits == 16u) {
                emit_i32_const(fc, (int32_t)(raw & 0xFFFFu));
            } else {
                emit_i32_const(fc, (int32_t)(uint32_t)raw);
            }
            break;
        }
        case PIR_OPER_IMM_FLOAT: {
            if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F32) {
                emit_f32_const(fc, (uint32_t)(op->u.imm_float.bits & 0xFFFFFFFFu));
            } else {
                emit_f64_const(fc, op->u.imm_float.bits);
            }
            break;
        }
        case PIR_OPER_SYM:
            emit_sym_addr(fc, sym_operand_name(fc->lm->mod, op), op->u.sym.offset);
            break;
        case PIR_OPER_UNDEF:
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN: {
            WasmValType vt = WASM_VAL_I32;
            (void)pir_type_to_wasm(ty, &vt);
            switch (vt) {
                case WASM_VAL_I32: emit_i32_const(fc, 0); break;
                case WASM_VAL_I64: emit_i64_const(fc, 0u); break;
                case WASM_VAL_F32: emit_f32_const(fc, 0u); break;
                case WASM_VAL_F64: emit_f64_const(fc, 0u); break;
            }
            break;
        }
    }
}

static void emit_store_result(WasmFuncCtx *fc, PirValueId vid) {
    if (vid == PIR_INVALID_ID) {
        emit_op(fc, WASM_OP_DROP);
    } else {
        emit_u32(fc, WASM_OP_LOCAL_SET, fc->val_local[vid]);
    }
}

/* Emit simultaneous parallel copy of edge arguments onto destination block params
 * using the Wasm operand stack (reads all sources before writing any destination). */
static void emit_edge_jump(WasmFuncCtx *fc, const PirBranchTarget *bt) {
    const PirBlock *dst = &fc->fn->blocks.data[bt->target];
    uint32_t n = bt->arg_count;
    if (n > dst->params.len) n = dst->params.len;
    for (uint32_t k = 0u; k < n; ++k) {
        PirValueId pid = dst->params.data[k];
        emit_operand(fc, &bt->args[k], fc->fn->values.data[pid].type);
    }
    for (uint32_t k = n; k > 0u; --k) {
        PirValueId pid = dst->params.data[k - 1u];
        emit_u32(fc, WASM_OP_LOCAL_SET, fc->val_local[pid]);
    }
    emit_i32_const(fc, (int32_t)bt->target);
    emit_u32(fc, WASM_OP_LOCAL_SET, fc->pc_local);
    emit_u32(fc, WASM_OP_BR, fc->dispatch_depth);
}

/* =========================================================================
 * Instruction Lowering Helpers
 * ========================================================================= */

static void emit_trap_if_cond_on_stack(WasmFuncCtx *fc) {
    emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_VOID);
    emit_op(fc, WASM_OP_UNREACHABLE);
    emit_op(fc, WASM_OP_END);
}

static void emit_add_sub_mul(WasmFuncCtx *fc, const PirInst *inst) {
    unsigned bits = pir_int_bits(inst->ty);
    bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
    bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

    if (!trap_s && !trap_u) {
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_operand(fc, &inst->operands[1], inst->ty);
        if (bits == 64u) {
            emit_op(fc, inst->op == PIR_OP_ADD ? WASM_OP_I64_ADD
                      : inst->op == PIR_OP_SUB ? WASM_OP_I64_SUB : WASM_OP_I64_MUL);
        } else {
            emit_op(fc, inst->op == PIR_OP_ADD ? WASM_OP_I32_ADD
                      : inst->op == PIR_OP_SUB ? WASM_OP_I32_SUB : WASM_OP_I32_MUL);
            emit_mask_subword(fc, bits);
        }
        emit_store_result(fc, inst->results[0]);
        return;
    }

    /* Trapping overflow arithmetic (add/sub/mul [trap_s] / [trap_u]) */
    if (bits == 64u) {
        uint32_t la = wf_tmp_i64(fc, 0u);
        uint32_t lb = wf_tmp_i64(fc, 1u);
        uint32_t lr = wf_tmp_i64(fc, 2u);
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_u32(fc, WASM_OP_LOCAL_SET, la);
        emit_operand(fc, &inst->operands[1], inst->ty);
        emit_u32(fc, WASM_OP_LOCAL_SET, lb);

        emit_u32(fc, WASM_OP_LOCAL_GET, la);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        emit_op(fc, inst->op == PIR_OP_ADD ? WASM_OP_I64_ADD
                  : inst->op == PIR_OP_SUB ? WASM_OP_I64_SUB : WASM_OP_I64_MUL);
        emit_u32(fc, WASM_OP_LOCAL_TEE, lr);
        emit_store_result(fc, inst->results[0]);

        if (inst->op == PIR_OP_ADD) {
            if (trap_u) {
                /* res < a */
                emit_u32(fc, WASM_OP_LOCAL_GET, lr);
                emit_u32(fc, WASM_OP_LOCAL_GET, la);
                emit_op(fc, WASM_OP_I64_LT_U);
                emit_trap_if_cond_on_stack(fc);
            }
            if (trap_s) {
                /* ((a ^ r) & (b ^ r)) < 0 */
                emit_u32(fc, WASM_OP_LOCAL_GET, la);
                emit_u32(fc, WASM_OP_LOCAL_GET, lr);
                emit_op(fc, WASM_OP_I64_XOR);
                emit_u32(fc, WASM_OP_LOCAL_GET, lb);
                emit_u32(fc, WASM_OP_LOCAL_GET, lr);
                emit_op(fc, WASM_OP_I64_XOR);
                emit_op(fc, WASM_OP_I64_AND);
                emit_i64_const(fc, 0u);
                emit_op(fc, WASM_OP_I64_LT_S);
                emit_trap_if_cond_on_stack(fc);
            }
        } else if (inst->op == PIR_OP_SUB) {
            if (trap_u) {
                /* a < b */
                emit_u32(fc, WASM_OP_LOCAL_GET, la);
                emit_u32(fc, WASM_OP_LOCAL_GET, lb);
                emit_op(fc, WASM_OP_I64_LT_U);
                emit_trap_if_cond_on_stack(fc);
            }
            if (trap_s) {
                /* ((a ^ b) & (a ^ r)) < 0 */
                emit_u32(fc, WASM_OP_LOCAL_GET, la);
                emit_u32(fc, WASM_OP_LOCAL_GET, lb);
                emit_op(fc, WASM_OP_I64_XOR);
                emit_u32(fc, WASM_OP_LOCAL_GET, la);
                emit_u32(fc, WASM_OP_LOCAL_GET, lr);
                emit_op(fc, WASM_OP_I64_XOR);
                emit_op(fc, WASM_OP_I64_AND);
                emit_i64_const(fc, 0u);
                emit_op(fc, WASM_OP_I64_LT_S);
                emit_trap_if_cond_on_stack(fc);
            }
        }
        /* Note: 64-bit mul [trap_s/trap_u] is pre-lowered by pir_legalize_optional_ops
         * because has_mul_wide == false. */
        return;
    }

    /* 8 / 16 / 32-bit trapping add / sub / mul: widen cleanly to i64! */
    uint32_t wla = wf_tmp_i64(fc, 0u);
    uint32_t wlb = wf_tmp_i64(fc, 1u);
    uint32_t wlr = wf_tmp_i64(fc, 2u);
    uint32_t a32 = wf_tmp_i32(fc, 0u);
    uint32_t b32 = wf_tmp_i32(fc, 1u);

    emit_operand(fc, &inst->operands[0], inst->ty);
    emit_u32(fc, WASM_OP_LOCAL_SET, a32);
    emit_operand(fc, &inst->operands[1], inst->ty);
    emit_u32(fc, WASM_OP_LOCAL_SET, b32);

    if (trap_u) {
        emit_u32(fc, WASM_OP_LOCAL_GET, a32);
        emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
        emit_u32(fc, WASM_OP_LOCAL_SET, wla);
        emit_u32(fc, WASM_OP_LOCAL_GET, b32);
        emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
        emit_u32(fc, WASM_OP_LOCAL_SET, wlb);

        emit_u32(fc, WASM_OP_LOCAL_GET, wla);
        emit_u32(fc, WASM_OP_LOCAL_GET, wlb);
        emit_op(fc, inst->op == PIR_OP_ADD ? WASM_OP_I64_ADD
                  : inst->op == PIR_OP_SUB ? WASM_OP_I64_SUB : WASM_OP_I64_MUL);
        emit_u32(fc, WASM_OP_LOCAL_TEE, wlr);
        uint64_t umax = (UINT64_C(1) << bits) - 1u;
        emit_i64_const(fc, umax);
        emit_op(fc, WASM_OP_I64_GT_U);
        emit_trap_if_cond_on_stack(fc);
    }
    if (trap_s) {
        emit_u32(fc, WASM_OP_LOCAL_GET, a32);
        emit_sext_subword_i32(fc, bits);
        emit_op(fc, WASM_OP_I64_EXTEND_I32_S);
        emit_u32(fc, WASM_OP_LOCAL_SET, wla);
        emit_u32(fc, WASM_OP_LOCAL_GET, b32);
        emit_sext_subword_i32(fc, bits);
        emit_op(fc, WASM_OP_I64_EXTEND_I32_S);
        emit_u32(fc, WASM_OP_LOCAL_SET, wlb);

        emit_u32(fc, WASM_OP_LOCAL_GET, wla);
        emit_u32(fc, WASM_OP_LOCAL_GET, wlb);
        emit_op(fc, inst->op == PIR_OP_ADD ? WASM_OP_I64_ADD
                  : inst->op == PIR_OP_SUB ? WASM_OP_I64_SUB : WASM_OP_I64_MUL);
        emit_u32(fc, WASM_OP_LOCAL_TEE, wlr);
        int64_t smin = -(INT64_C(1) << (bits - 1u));
        int64_t smax = (INT64_C(1) << (bits - 1u)) - 1;
        emit_i64_const(fc, (uint64_t)smin);
        emit_op(fc, WASM_OP_I64_LT_S);
        emit_u32(fc, WASM_OP_LOCAL_GET, wlr);
        emit_i64_const(fc, (uint64_t)smax);
        emit_op(fc, WASM_OP_I64_GT_S);
        emit_op(fc, WASM_OP_I32_OR);
        emit_trap_if_cond_on_stack(fc);
    }

    emit_u32(fc, WASM_OP_LOCAL_GET, wlr);
    emit_op(fc, WASM_OP_I32_WRAP_I64);
    emit_mask_subword(fc, bits);
    emit_store_result(fc, inst->results[0]);
}

static void emit_div_rem(WasmFuncCtx *fc, const PirInst *inst) {
    unsigned bits = pir_int_bits(inst->ty);
    bool is_signed = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_div    = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_DIV_U);
    bool is_wrap   = (inst->flags & PIR_FLAG_WRAP) != 0u;
    bool is_unsafe = (inst->flags & PIR_FLAG_UNSAFE) != 0u;
    bool is_trap   = !is_wrap && !is_unsafe; /* Default flagless div/rem is [trap] */

    if (!is_signed) {
        /* Unsigned div/rem: Wasm natively traps on div-by-zero; inputs already zero-extended. */
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_operand(fc, &inst->operands[1], inst->ty);
        if (bits == 64u) {
            emit_op(fc, is_div ? WASM_OP_I64_DIV_U : WASM_OP_I64_REM_U);
        } else {
            emit_op(fc, is_div ? WASM_OP_I32_DIV_U : WASM_OP_I32_REM_U);
        }
        emit_store_result(fc, inst->results[0]);
        return;
    }

    /* Signed div/rem: handle INT_MIN / -1 wrap vs trap discrepancies between PIR and Wasm. */
    if (bits == 64u) {
        uint32_t la = wf_tmp_i64(fc, 0u);
        uint32_t lb = wf_tmp_i64(fc, 1u);
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_u32(fc, WASM_OP_LOCAL_SET, la);
        emit_operand(fc, &inst->operands[1], inst->ty);
        emit_u32(fc, WASM_OP_LOCAL_SET, lb);

        if (is_div && is_wrap) {
            /* INT_MIN / -1 wraps to INT_MIN instead of trapping */
            emit_u32(fc, WASM_OP_LOCAL_GET, la);
            emit_i64_const(fc, UINT64_C(0x8000000000000000));
            emit_op(fc, WASM_OP_I64_EQ);
            emit_u32(fc, WASM_OP_LOCAL_GET, lb);
            emit_i64_const(fc, UINT64_MAX);
            emit_op(fc, WASM_OP_I64_EQ);
            emit_op(fc, WASM_OP_I32_AND);
            emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_I64);
            emit_i64_const(fc, UINT64_C(0x8000000000000000));
            emit_op(fc, WASM_OP_ELSE);
            emit_u32(fc, WASM_OP_LOCAL_GET, la);
            emit_u32(fc, WASM_OP_LOCAL_GET, lb);
            emit_op(fc, WASM_OP_I64_DIV_S);
            emit_op(fc, WASM_OP_END);
        } else {
            if (!is_div && is_trap) {
                /* rem_s [trap] must trap on INT_MIN % -1 (Wasm rem_s returns 0) */
                emit_u32(fc, WASM_OP_LOCAL_GET, la);
                emit_i64_const(fc, UINT64_C(0x8000000000000000));
                emit_op(fc, WASM_OP_I64_EQ);
                emit_u32(fc, WASM_OP_LOCAL_GET, lb);
                emit_i64_const(fc, UINT64_MAX);
                emit_op(fc, WASM_OP_I64_EQ);
                emit_op(fc, WASM_OP_I32_AND);
                emit_trap_if_cond_on_stack(fc);
            }
            emit_u32(fc, WASM_OP_LOCAL_GET, la);
            emit_u32(fc, WASM_OP_LOCAL_GET, lb);
            emit_op(fc, is_div ? WASM_OP_I64_DIV_S : WASM_OP_I64_REM_S);
        }
        emit_store_result(fc, inst->results[0]);
        return;
    }

    /* 8 / 16 / 32-bit signed div/rem */
    uint32_t la = wf_tmp_i32(fc, 0u);
    uint32_t lb = wf_tmp_i32(fc, 1u);
    int32_t smin32 = (bits == 8u) ? -128 : (bits == 16u) ? -32768 : (int32_t)0x80000000u;

    emit_operand(fc, &inst->operands[0], inst->ty);
    emit_sext_subword_i32(fc, bits);
    emit_u32(fc, WASM_OP_LOCAL_SET, la);

    emit_operand(fc, &inst->operands[1], inst->ty);
    emit_sext_subword_i32(fc, bits);
    emit_u32(fc, WASM_OP_LOCAL_SET, lb);

    if (bits == 32u && is_div && is_wrap) {
        emit_u32(fc, WASM_OP_LOCAL_GET, la);
        emit_i32_const(fc, smin32);
        emit_op(fc, WASM_OP_I32_EQ);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        emit_i32_const(fc, -1);
        emit_op(fc, WASM_OP_I32_EQ);
        emit_op(fc, WASM_OP_I32_AND);
        emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_I32);
        emit_i32_const(fc, smin32);
        emit_op(fc, WASM_OP_ELSE);
        emit_u32(fc, WASM_OP_LOCAL_GET, la);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        emit_op(fc, WASM_OP_I32_DIV_S);
        emit_op(fc, WASM_OP_END);
    } else {
        /* Trap on SMIN / -1 or SMIN % -1 for i8/i16 or rem_s.i32 when [trap] is set */
        if (is_trap && (bits < 32u || !is_div)) {
            emit_u32(fc, WASM_OP_LOCAL_GET, la);
            emit_i32_const(fc, smin32);
            emit_op(fc, WASM_OP_I32_EQ);
            emit_u32(fc, WASM_OP_LOCAL_GET, lb);
            emit_i32_const(fc, -1);
            emit_op(fc, WASM_OP_I32_EQ);
            emit_op(fc, WASM_OP_I32_AND);
            emit_trap_if_cond_on_stack(fc);
        }
        emit_u32(fc, WASM_OP_LOCAL_GET, la);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        emit_op(fc, is_div ? WASM_OP_I32_DIV_S : WASM_OP_I32_REM_S);
        emit_mask_subword(fc, bits);
    }
    emit_store_result(fc, inst->results[0]);
}

static void emit_shift(WasmFuncCtx *fc, const PirInst *inst) {
    unsigned bits = pir_int_bits(inst->ty);
    bool is_trap  = (inst->flags & PIR_FLAG_TRAP) != 0u;

    if (bits == 64u) {
        uint32_t lb = wf_tmp_i64(fc, 0u);
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_operand(fc, &inst->operands[1], inst->ty);
        if (is_trap) {
            emit_u32(fc, WASM_OP_LOCAL_TEE, lb);
            emit_i64_const(fc, 64u);
            emit_op(fc, WASM_OP_I64_GE_U);
            emit_trap_if_cond_on_stack(fc);
            emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        }
        emit_op(fc, inst->op == PIR_OP_SHL ? WASM_OP_I64_SHL
                  : inst->op == PIR_OP_SHR ? WASM_OP_I64_SHR_U : WASM_OP_I64_SHR_S);
        emit_store_result(fc, inst->results[0]);
        return;
    }

    uint32_t lb = wf_tmp_i32(fc, 0u);
    emit_operand(fc, &inst->operands[0], inst->ty);
    if (inst->op == PIR_OP_SAR && bits < 32u) {
        emit_sext_subword_i32(fc, bits);
    }
    emit_operand(fc, &inst->operands[1], inst->ty);
    if (is_trap) {
        emit_u32(fc, WASM_OP_LOCAL_TEE, lb);
        emit_i32_const(fc, (int32_t)bits);
        emit_op(fc, WASM_OP_I32_GE_U);
        emit_trap_if_cond_on_stack(fc);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
    }
    if (bits < 32u) {
        emit_i32_const(fc, (int32_t)(bits - 1u));
        emit_op(fc, WASM_OP_I32_AND);
    }
    emit_op(fc, inst->op == PIR_OP_SHL ? WASM_OP_I32_SHL
              : inst->op == PIR_OP_SHR ? WASM_OP_I32_SHR_U : WASM_OP_I32_SHR_S);
    emit_mask_subword(fc, bits);
    emit_store_result(fc, inst->results[0]);
}

static void emit_bitop(WasmFuncCtx *fc, const PirInst *inst) {
    unsigned bits = pir_int_bits(inst->ty);
    if (inst->op == PIR_OP_CLZ) {
        emit_operand(fc, &inst->operands[0], inst->ty);
        if (bits == 64u) {
            emit_op(fc, WASM_OP_I64_CLZ);
        } else {
            emit_op(fc, WASM_OP_I32_CLZ);
            if (bits < 32u) {
                emit_i32_const(fc, (int32_t)(32u - bits));
                emit_op(fc, WASM_OP_I32_SUB);
            }
        }
    } else if (inst->op == PIR_OP_CTZ) {
        emit_operand(fc, &inst->operands[0], inst->ty);
        if (bits == 64u) {
            emit_op(fc, WASM_OP_I64_CTZ);
        } else {
            if (bits < 32u) {
                emit_i32_const(fc, (int32_t)(1u << bits));
                emit_op(fc, WASM_OP_I32_OR);
            }
            emit_op(fc, WASM_OP_I32_CTZ);
        }
    } else if (inst->op == PIR_OP_POPCNT) {
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_op(fc, bits == 64u ? WASM_OP_I64_POPCNT : WASM_OP_I32_POPCNT);
    } else if (inst->op == PIR_OP_ROTL || inst->op == PIR_OP_ROTR) {
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_operand(fc, &inst->operands[1], inst->ty);
        if (bits == 64u) {
            emit_op(fc, inst->op == PIR_OP_ROTL ? WASM_OP_I64_ROTL : WASM_OP_I64_ROTR);
        } else {
            emit_op(fc, inst->op == PIR_OP_ROTL ? WASM_OP_I32_ROTL : WASM_OP_I32_ROTR);
        }
    } else if (inst->op == PIR_OP_BSWAP) {
        if (bits == 16u) {
            uint32_t lx = wf_tmp_i32(fc, 0u);
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_u32(fc, WASM_OP_LOCAL_TEE, lx);
            emit_i32_const(fc, 8);
            emit_op(fc, WASM_OP_I32_SHL);
            emit_i32_const(fc, 0xFF00);
            emit_op(fc, WASM_OP_I32_AND);
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i32_const(fc, 8);
            emit_op(fc, WASM_OP_I32_SHR_U);
            emit_i32_const(fc, 0xFF);
            emit_op(fc, WASM_OP_I32_AND);
            emit_op(fc, WASM_OP_I32_OR);
        } else if (bits == 32u) {
            uint32_t lx = wf_tmp_i32(fc, 0u);
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_u32(fc, WASM_OP_LOCAL_SET, lx);
            /* ((x & 0xFF) << 24) | ((x & 0xFF00) << 8) | ((x >> 8) & 0xFF00) | (x >> 24) */
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i32_const(fc, 24);
            emit_op(fc, WASM_OP_I32_SHL);
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i32_const(fc, 0xFF00);
            emit_op(fc, WASM_OP_I32_AND);
            emit_i32_const(fc, 8);
            emit_op(fc, WASM_OP_I32_SHL);
            emit_op(fc, WASM_OP_I32_OR);
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i32_const(fc, 8);
            emit_op(fc, WASM_OP_I32_SHR_U);
            emit_i32_const(fc, 0xFF00);
            emit_op(fc, WASM_OP_I32_AND);
            emit_op(fc, WASM_OP_I32_OR);
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i32_const(fc, 24);
            emit_op(fc, WASM_OP_I32_SHR_U);
            emit_op(fc, WASM_OP_I32_OR);
        } else if (bits == 64u) {
            /* 3-stage parallel byte swap on i64 */
            uint32_t lx = wf_tmp_i64(fc, 0u);
            emit_operand(fc, &inst->operands[0], inst->ty);
            /* Stage 1: swap 32-bit halves via rotr 32 */
            emit_i64_const(fc, 32u);
            emit_op(fc, WASM_OP_I64_ROTR);
            emit_u32(fc, WASM_OP_LOCAL_SET, lx);
            /* Stage 2: swap 16-bit halves within each 32-bit half */
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i64_const(fc, UINT64_C(0x0000FFFF0000FFFF));
            emit_op(fc, WASM_OP_I64_AND);
            emit_i64_const(fc, 16u);
            emit_op(fc, WASM_OP_I64_SHL);
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i64_const(fc, 16u);
            emit_op(fc, WASM_OP_I64_SHR_U);
            emit_i64_const(fc, UINT64_C(0x0000FFFF0000FFFF));
            emit_op(fc, WASM_OP_I64_AND);
            emit_op(fc, WASM_OP_I64_OR);
            emit_u32(fc, WASM_OP_LOCAL_SET, lx);
            /* Stage 3: swap adjacent bytes */
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i64_const(fc, UINT64_C(0x00FF00FF00FF00FF));
            emit_op(fc, WASM_OP_I64_AND);
            emit_i64_const(fc, 8u);
            emit_op(fc, WASM_OP_I64_SHL);
            emit_u32(fc, WASM_OP_LOCAL_GET, lx);
            emit_i64_const(fc, 8u);
            emit_op(fc, WASM_OP_I64_SHR_U);
            emit_i64_const(fc, UINT64_C(0x00FF00FF00FF00FF));
            emit_op(fc, WASM_OP_I64_AND);
            emit_op(fc, WASM_OP_I64_OR);
        } else {
            emit_operand(fc, &inst->operands[0], inst->ty);
        }
    }
    emit_store_result(fc, inst->results[0]);
}

static void emit_icmp(WasmFuncCtx *fc, const PirInst *inst) {
    unsigned bits = pir_int_bits(inst->ty);
    bool is_signed = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                      inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
    emit_operand(fc, &inst->operands[0], inst->ty);
    if (is_signed && bits < 32u) emit_sext_subword_i32(fc, bits);
    emit_operand(fc, &inst->operands[1], inst->ty);
    if (is_signed && bits < 32u) emit_sext_subword_i32(fc, bits);

    if (bits == 64u) {
        if      (inst->op == PIR_OP_CMP_EQ)   emit_op(fc, WASM_OP_I64_EQ);
        else if (inst->op == PIR_OP_CMP_NE)   emit_op(fc, WASM_OP_I64_NE);
        else if (inst->op == PIR_OP_CMP_LT_S) emit_op(fc, WASM_OP_I64_LT_S);
        else if (inst->op == PIR_OP_CMP_LT_U) emit_op(fc, WASM_OP_I64_LT_U);
        else if (inst->op == PIR_OP_CMP_LE_S) emit_op(fc, WASM_OP_I64_LE_S);
        else if (inst->op == PIR_OP_CMP_LE_U) emit_op(fc, WASM_OP_I64_LE_U);
        else if (inst->op == PIR_OP_CMP_GT_S) emit_op(fc, WASM_OP_I64_GT_S);
        else if (inst->op == PIR_OP_CMP_GT_U) emit_op(fc, WASM_OP_I64_GT_U);
        else if (inst->op == PIR_OP_CMP_GE_S) emit_op(fc, WASM_OP_I64_GE_S);
        else if (inst->op == PIR_OP_CMP_GE_U) emit_op(fc, WASM_OP_I64_GE_U);
    } else {
        if      (inst->op == PIR_OP_CMP_EQ)   emit_op(fc, WASM_OP_I32_EQ);
        else if (inst->op == PIR_OP_CMP_NE)   emit_op(fc, WASM_OP_I32_NE);
        else if (inst->op == PIR_OP_CMP_LT_S) emit_op(fc, WASM_OP_I32_LT_S);
        else if (inst->op == PIR_OP_CMP_LT_U) emit_op(fc, WASM_OP_I32_LT_U);
        else if (inst->op == PIR_OP_CMP_LE_S) emit_op(fc, WASM_OP_I32_LE_S);
        else if (inst->op == PIR_OP_CMP_LE_U) emit_op(fc, WASM_OP_I32_LE_U);
        else if (inst->op == PIR_OP_CMP_GT_S) emit_op(fc, WASM_OP_I32_GT_S);
        else if (inst->op == PIR_OP_CMP_GT_U) emit_op(fc, WASM_OP_I32_GT_U);
        else if (inst->op == PIR_OP_CMP_GE_S) emit_op(fc, WASM_OP_I32_GE_S);
        else if (inst->op == PIR_OP_CMP_GE_U) emit_op(fc, WASM_OP_I32_GE_U);
    }
    emit_store_result(fc, inst->results[0]);
}

static void emit_fcmp(WasmFuncCtx *fc, const PirInst *inst) {
    bool is_f32 = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_F32);
    if (inst->op == PIR_OP_FCMP_ONE || inst->op == PIR_OP_FCMP_UEQ) {
        /* ONE = (a < b) | (a > b); UEQ = eqz((a < b) | (a > b)) */
        uint32_t la = is_f32 ? wf_tmp_f32(fc, 0u) : wf_tmp_f64(fc, 0u);
        uint32_t lb = is_f32 ? wf_tmp_f32(fc, 1u) : wf_tmp_f64(fc, 1u);
        emit_operand(fc, &inst->operands[0], inst->ty);
        emit_u32(fc, WASM_OP_LOCAL_SET, la);
        emit_operand(fc, &inst->operands[1], inst->ty);
        emit_u32(fc, WASM_OP_LOCAL_SET, lb);
        emit_u32(fc, WASM_OP_LOCAL_GET, la);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        emit_op(fc, is_f32 ? WASM_OP_F32_LT : WASM_OP_F64_LT);
        emit_u32(fc, WASM_OP_LOCAL_GET, la);
        emit_u32(fc, WASM_OP_LOCAL_GET, lb);
        emit_op(fc, is_f32 ? WASM_OP_F32_GT : WASM_OP_F64_GT);
        emit_op(fc, WASM_OP_I32_OR);
        if (inst->op == PIR_OP_FCMP_UEQ) emit_op(fc, WASM_OP_I32_EQZ);
        emit_store_result(fc, inst->results[0]);
        return;
    }

    emit_operand(fc, &inst->operands[0], inst->ty);
    emit_operand(fc, &inst->operands[1], inst->ty);
    if      (inst->op == PIR_OP_FCMP_OEQ) emit_op(fc, is_f32 ? WASM_OP_F32_EQ : WASM_OP_F64_EQ);
    else if (inst->op == PIR_OP_FCMP_UNE) emit_op(fc, is_f32 ? WASM_OP_F32_NE : WASM_OP_F64_NE);
    else if (inst->op == PIR_OP_FCMP_OLT) emit_op(fc, is_f32 ? WASM_OP_F32_LT : WASM_OP_F64_LT);
    else if (inst->op == PIR_OP_FCMP_OLE) emit_op(fc, is_f32 ? WASM_OP_F32_LE : WASM_OP_F64_LE);
    else if (inst->op == PIR_OP_FCMP_OGT) emit_op(fc, is_f32 ? WASM_OP_F32_GT : WASM_OP_F64_GT);
    else if (inst->op == PIR_OP_FCMP_OGE) emit_op(fc, is_f32 ? WASM_OP_F32_GE : WASM_OP_F64_GE);
    else if (inst->op == PIR_OP_FCMP_ULT) {
        emit_op(fc, is_f32 ? WASM_OP_F32_GE : WASM_OP_F64_GE);
        emit_op(fc, WASM_OP_I32_EQZ);
    } else if (inst->op == PIR_OP_FCMP_ULE) {
        emit_op(fc, is_f32 ? WASM_OP_F32_GT : WASM_OP_F64_GT);
        emit_op(fc, WASM_OP_I32_EQZ);
    } else if (inst->op == PIR_OP_FCMP_UGT) {
        emit_op(fc, is_f32 ? WASM_OP_F32_LE : WASM_OP_F64_LE);
        emit_op(fc, WASM_OP_I32_EQZ);
    } else if (inst->op == PIR_OP_FCMP_UGE) {
        emit_op(fc, is_f32 ? WASM_OP_F32_LT : WASM_OP_F64_LT);
        emit_op(fc, WASM_OP_I32_EQZ);
    }
    emit_store_result(fc, inst->results[0]);
}

static PirType operand_type(const WasmFuncCtx *fc, const PirOperand *op) {
    if (op->kind == PIR_OPER_VAL && op->u.val < fc->fn->values.len) {
        return fc->fn->values.data[op->u.val].type;
    }
    return op->type;
}

static void emit_fptoint(WasmFuncCtx *fc, const PirInst *inst) {
    bool is_signed = (inst->op == PIR_OP_FPTOSI);
    bool is_trap   = (inst->flags & PIR_FLAG_TRAP) != 0u;
    bool is_unsafe = (inst->flags & PIR_FLAG_UNSAFE) != 0u;
    bool is_sat    = !is_trap && !is_unsafe; /* Default flagless fptosi/fptoui is [sat] */
    PirType src_ty = operand_type(fc, &inst->operands[0]);
    bool is_f32    = (src_ty.kind == PIR_TYPE_SCALAR && src_ty.u.scalar == PIR_SCALAR_F32);
    unsigned dbits = pir_int_bits(inst->ty);

    emit_operand(fc, &inst->operands[0], src_ty);
    if (dbits == 64u) {
        if (is_trap) {
            emit_op(fc, is_f32
                    ? (is_signed ? WASM_OP_I64_TRUNC_F32_S : WASM_OP_I64_TRUNC_F32_U)
                    : (is_signed ? WASM_OP_I64_TRUNC_F64_S : WASM_OP_I64_TRUNC_F64_U));
        } else {
            emit_op(fc, is_f32
                    ? (is_signed ? WASM_OP_I64_TRUNC_SAT_F32_S : WASM_OP_I64_TRUNC_SAT_F32_U)
                    : (is_signed ? WASM_OP_I64_TRUNC_SAT_F64_S : WASM_OP_I64_TRUNC_SAT_F64_U));
        }
        emit_store_result(fc, inst->results[0]);
        return;
    }

    /* i32 / i16 / i8 destination */
    if (is_trap) {
        emit_op(fc, is_f32
                ? (is_signed ? WASM_OP_I32_TRUNC_F32_S : WASM_OP_I32_TRUNC_F32_U)
                : (is_signed ? WASM_OP_I32_TRUNC_F64_S : WASM_OP_I32_TRUNC_F64_U));
        if (dbits < 32u) {
            uint32_t lv = wf_tmp_i32(fc, 0u);
            emit_u32(fc, WASM_OP_LOCAL_TEE, lv);
            if (is_signed) {
                int32_t lo = (dbits == 8u) ? -128 : -32768;
                int32_t hi = (dbits == 8u) ? 127 : 32767;
                emit_i32_const(fc, lo);
                emit_op(fc, WASM_OP_I32_LT_S);
                emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                emit_i32_const(fc, hi);
                emit_op(fc, WASM_OP_I32_GT_S);
                emit_op(fc, WASM_OP_I32_OR);
                emit_trap_if_cond_on_stack(fc);
            } else {
                uint32_t hi = (dbits == 8u) ? 255u : 65535u;
                emit_i32_const(fc, (int32_t)hi);
                emit_op(fc, WASM_OP_I32_GT_U);
                emit_trap_if_cond_on_stack(fc);
            }
            emit_u32(fc, WASM_OP_LOCAL_GET, lv);
            emit_mask_subword(fc, dbits);
        }
    } else {
        emit_op(fc, is_f32
                ? (is_signed ? WASM_OP_I32_TRUNC_SAT_F32_S : WASM_OP_I32_TRUNC_SAT_F32_U)
                : (is_signed ? WASM_OP_I32_TRUNC_SAT_F64_S : WASM_OP_I32_TRUNC_SAT_F64_U));
        if (dbits < 32u) {
            if (is_sat) {
                uint32_t lv = wf_tmp_i32(fc, 0u);
                emit_u32(fc, WASM_OP_LOCAL_SET, lv);
                if (is_signed) {
                    int32_t lo = (dbits == 8u) ? -128 : -32768;
                    int32_t hi = (dbits == 8u) ? 127 : 32767;
                    emit_i32_const(fc, lo);
                    emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                    emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                    emit_i32_const(fc, lo);
                    emit_op(fc, WASM_OP_I32_LT_S);
                    emit_op(fc, WASM_OP_SELECT);
                    emit_u32(fc, WASM_OP_LOCAL_SET, lv);
                    emit_i32_const(fc, hi);
                    emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                    emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                    emit_i32_const(fc, hi);
                    emit_op(fc, WASM_OP_I32_GT_S);
                    emit_op(fc, WASM_OP_SELECT);
                } else {
                    uint32_t hi = (dbits == 8u) ? 255u : 65535u;
                    emit_i32_const(fc, (int32_t)hi);
                    emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                    emit_u32(fc, WASM_OP_LOCAL_GET, lv);
                    emit_i32_const(fc, (int32_t)hi);
                    emit_op(fc, WASM_OP_I32_GT_U);
                    emit_op(fc, WASM_OP_SELECT);
                }
            }
            emit_mask_subword(fc, dbits);
        }
    }
    emit_store_result(fc, inst->results[0]);
}

static void emit_call_inst(WasmFuncCtx *fc, const PirInst *inst) {
    bool is_indirect = (inst->op == PIR_OP_CALL_INDIRECT);
    uint32_t nargs = (inst->operand_count > 0u) ? (inst->operand_count - 1u) : 0u;

    const PirParamDecl *cal_params = NULL;
    uint32_t fixed_count = nargs;
    bool is_variadic = false;
    uint32_t wasm_callee_idx = UINT32_MAX;
    uint32_t wasm_sig_idx    = UINT32_MAX;
    bool is_weak_undef_call  = false;
    bool via_sig_mismatch_indirect = false;
    uint32_t callee_table_slot = 0u;
    PirType ret_ty = inst->ty;

    if (!is_indirect) {
        uint32_t fi = find_func_id_by_name(fc->lm->mod, sym_operand_name(fc->lm->mod, &inst->operands[0]));
        if (fi != PIR_INVALID_ID) {
            const PirFunction *callee = &fc->lm->mod->funcs.data[fi];
            cal_params      = callee->params;
            fixed_count     = callee->param_count;
            is_variadic     = callee->is_variadic;
            wasm_callee_idx = fc->lm->func_wasm_idx[fi];
            ret_ty          = callee->ret_type;
            if (wasm_callee_idx == UINT32_MAX) {
                is_weak_undef_call = true;
            } else if (inst->sig_id < fc->lm->mod->sigs.len) {
                const PirSigDef *sig = &fc->lm->mod->sigs.data[inst->sig_id];
                cal_params   = sig->params;
                fixed_count  = sig->param_count;
                is_variadic  = sig->is_variadic;
                ret_ty       = sig->ret_type;
                wasm_sig_idx = fc->lm->sig_type_idx[inst->sig_id];
                if (wasm_sig_idx != fc->lm->func_type_idx[fi]) {
                    via_sig_mismatch_indirect = true;
                    callee_table_slot = fc->lm->func_table_slot[fi];
                }
            }
        }
    } else if (inst->sig_id < fc->lm->mod->sigs.len) {
        const PirSigDef *sig = &fc->lm->mod->sigs.data[inst->sig_id];
        cal_params   = sig->params;
        fixed_count  = sig->param_count;
        is_variadic  = sig->is_variadic;
        wasm_sig_idx = fc->lm->sig_type_idx[inst->sig_id];
        ret_ty       = sig->ret_type;
    }

    if (is_weak_undef_call) {
        emit_op(fc, WASM_OP_UNREACHABLE);
        return;
    }

    /* Pack variadic extra arguments onto the shadow stack if needed. */
    uint32_t va_buf_size = 0u;
    uint32_t va_buf_loc  = UINT32_MAX;
    uint32_t va_sp_save  = UINT32_MAX;
    if (is_variadic && nargs > fixed_count) {
        for (uint32_t k = fixed_count; k < nargs; ++k) {
            PirType aty = inst->operands[1u + k].type;
            uint32_t sz = (pir_int_bits(aty) == 64u ||
                           (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F64))
                          ? 8u : 4u;
            va_buf_size += sz;
        }
        va_buf_size = align_up_u32(va_buf_size, 16u);
        va_sp_save  = wf_tmp_i32(fc, 2u);
        va_buf_loc  = wf_tmp_i32(fc, 3u);
        /* Save current SP and allocate vararg buffer */
        emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
        emit_u32(fc, WASM_OP_LOCAL_TEE, va_sp_save);
        emit_i32_const(fc, (int32_t)va_buf_size);
        emit_op(fc, WASM_OP_I32_SUB);
        emit_u32(fc, WASM_OP_LOCAL_TEE, va_buf_loc);
        emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);

        uint32_t off = 0u;
        for (uint32_t k = fixed_count; k < nargs; ++k) {
            const PirOperand *aop = &inst->operands[1u + k];
            PirType aty = aop->type;
            emit_u32(fc, WASM_OP_LOCAL_GET, va_buf_loc);
            emit_operand(fc, aop, aty);
            if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_I64) {
                emit_mem(fc, WASM_OP_I64_STORE, 4u, 8u, off);
                off += 8u;
            } else if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F64) {
                emit_mem(fc, WASM_OP_F64_STORE, 4u, 8u, off);
                off += 8u;
            } else if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F32) {
                emit_mem(fc, WASM_OP_F32_STORE, 4u, 4u, off);
                off += 4u;
            } else {
                emit_mem(fc, WASM_OP_I32_STORE, 4u, 4u, off);
                off += 4u;
            }
        }
    }

    /* Push fixed arguments */
    uint32_t push_n = is_variadic ? fixed_count : nargs;
    for (uint32_t k = 0u; k < push_n; ++k) {
        PirType pty = (cal_params && k < fixed_count) ? cal_params[k].type
                                                      : inst->operands[1u + k].type;
        if (k < nargs) {
            emit_operand(fc, &inst->operands[1u + k], pty);
        } else {
            PirOperand undef_op;
            memset(&undef_op, 0, sizeof(undef_op));
            undef_op.kind = PIR_OPER_UNDEF;
            undef_op.type = pty;
            emit_operand(fc, &undef_op, pty);
        }
    }

    /* Push trailing vararg pointer if variadic */
    if (is_variadic) {
        if (va_buf_loc != UINT32_MAX) {
            emit_u32(fc, WASM_OP_LOCAL_GET, va_buf_loc);
        } else {
            emit_i32_const(fc, 0);
        }
    }

    /* Emit call or call_indirect */
    if (!is_indirect && !via_sig_mismatch_indirect) {
        emit_u32(fc, WASM_OP_CALL, wasm_callee_idx);
    } else if (via_sig_mismatch_indirect) {
        emit_i32_const(fc, (int32_t)callee_table_slot);
        emit_u32(fc, WASM_OP_CALL_INDIRECT, wasm_sig_idx);
    } else {
        emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
        emit_u32(fc, WASM_OP_CALL_INDIRECT, wasm_sig_idx);
    }

    /* Store or drop return value, masking sub-word i8/i16 returns */
    if (!pir_type_is_void(ret_ty)) {
        unsigned rbits = pir_int_bits(ret_ty);
        if (ret_ty.kind == PIR_TYPE_SCALAR && (rbits == 8u || rbits == 16u)) {
            emit_mask_subword(fc, rbits);
        }
        emit_store_result(fc, inst->results[0]);
    }

    /* Restore shadow stack pointer after variadic call */
    if (va_sp_save != UINT32_MAX) {
        emit_u32(fc, WASM_OP_LOCAL_GET, va_sp_save);
        emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
    }
}

static bool emit_lir_inst(WasmFuncCtx *fc, PirInstId iid) {
    const PirInst *inst = &fc->fn->insts.data[iid];
    switch (inst->op) {
        case PIR_OP_CONST:
        case PIR_OP_COPY:
        case PIR_OP_ADDR:
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL:
            emit_add_sub_mul(fc, inst);
            return true;

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            emit_div_rem(fc, inst);
            return true;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            unsigned bits = pir_int_bits(inst->ty);
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_operand(fc, &inst->operands[1], inst->ty);
            if (bits == 64u) {
                emit_op(fc, inst->op == PIR_OP_AND ? WASM_OP_I64_AND
                          : inst->op == PIR_OP_OR  ? WASM_OP_I64_OR : WASM_OP_I64_XOR);
            } else {
                emit_op(fc, inst->op == PIR_OP_AND ? WASM_OP_I32_AND
                          : inst->op == PIR_OP_OR  ? WASM_OP_I32_OR : WASM_OP_I32_XOR);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR:
            emit_shift(fc, inst);
            return true;

        case PIR_OP_CLZ:
        case PIR_OP_CTZ:
        case PIR_OP_POPCNT:
        case PIR_OP_BSWAP:
        case PIR_OP_ROTL:
        case PIR_OP_ROTR:
            emit_bitop(fc, inst);
            return true;

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            bool is_f32 = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_F32);
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_operand(fc, &inst->operands[1], inst->ty);
            if (is_f32) {
                emit_op(fc, inst->op == PIR_OP_FADD ? WASM_OP_F32_ADD
                          : inst->op == PIR_OP_FSUB ? WASM_OP_F32_SUB
                          : inst->op == PIR_OP_FMUL ? WASM_OP_F32_MUL : WASM_OP_F32_DIV);
            } else {
                emit_op(fc, inst->op == PIR_OP_FADD ? WASM_OP_F64_ADD
                          : inst->op == PIR_OP_FSUB ? WASM_OP_F64_SUB
                          : inst->op == PIR_OP_FMUL ? WASM_OP_F64_MUL : WASM_OP_F64_DIV);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT:
        case PIR_OP_FLOOR:
        case PIR_OP_CEIL:
        case PIR_OP_FTRUNC: {
            bool is_f32 = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_F32);
            emit_operand(fc, &inst->operands[0], inst->ty);
            if (inst->op == PIR_OP_FNEG)        emit_op(fc, is_f32 ? WASM_OP_F32_NEG   : WASM_OP_F64_NEG);
            else if (inst->op == PIR_OP_FABS)   emit_op(fc, is_f32 ? WASM_OP_F32_ABS   : WASM_OP_F64_ABS);
            else if (inst->op == PIR_OP_FSQRT)  emit_op(fc, is_f32 ? WASM_OP_F32_SQRT  : WASM_OP_F64_SQRT);
            else if (inst->op == PIR_OP_FLOOR)  emit_op(fc, is_f32 ? WASM_OP_F32_FLOOR : WASM_OP_F64_FLOOR);
            else if (inst->op == PIR_OP_CEIL)   emit_op(fc, is_f32 ? WASM_OP_F32_CEIL  : WASM_OP_F64_CEIL);
            else                                emit_op(fc, is_f32 ? WASM_OP_F32_TRUNC : WASM_OP_F64_TRUNC);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U:
            emit_icmp(fc, inst);
            return true;

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            emit_fcmp(fc, inst);
            return true;

        case PIR_OP_SELECT:
            /* Wasm select pops [val1 (true), val2 (false), cond] */
            emit_operand(fc, &inst->operands[1], inst->ty);
            emit_operand(fc, &inst->operands[2], inst->ty);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
            emit_op(fc, WASM_OP_SELECT);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_ZEXT: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            unsigned sbits = pir_int_bits(src_ty);
            unsigned dbits = pir_int_bits(inst->ty);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (sbits < 64u && dbits == 64u) {
                emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_SEXT: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            unsigned sbits = pir_int_bits(src_ty);
            unsigned dbits = pir_int_bits(inst->ty);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (sbits < 32u) emit_sext_subword_i32(fc, sbits);
            if (dbits == 64u) {
                if (sbits < 64u) emit_op(fc, WASM_OP_I64_EXTEND_I32_S);
            } else {
                emit_mask_subword(fc, dbits);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_TRUNC: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            unsigned sbits = pir_int_bits(src_ty);
            unsigned dbits = pir_int_bits(inst->ty);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (sbits == 64u && dbits < 64u) {
                emit_op(fc, WASM_OP_I32_WRAP_I64);
            }
            emit_mask_subword(fc, dbits);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI:
            emit_fptoint(fc, inst);
            return true;

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            bool is_signed = (inst->op == PIR_OP_SITOFP);
            bool dst_f32   = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_F32);
            unsigned sbits = pir_int_bits(src_ty);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (sbits == 64u) {
                emit_op(fc, dst_f32
                        ? (is_signed ? WASM_OP_F32_CONVERT_I64_S : WASM_OP_F32_CONVERT_I64_U)
                        : (is_signed ? WASM_OP_F64_CONVERT_I64_S : WASM_OP_F64_CONVERT_I64_U));
            } else {
                if (is_signed && sbits < 32u) emit_sext_subword_i32(fc, sbits);
                emit_op(fc, dst_f32
                        ? (is_signed ? WASM_OP_F32_CONVERT_I32_S : WASM_OP_F32_CONVERT_I32_U)
                        : (is_signed ? WASM_OP_F64_CONVERT_I32_S : WASM_OP_F64_CONVERT_I32_U));
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_FPEXT:
            emit_operand(fc, &inst->operands[0], operand_type(fc, &inst->operands[0]));
            emit_op(fc, WASM_OP_F64_PROMOTE_F32);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_FPTRUNC:
            emit_operand(fc, &inst->operands[0], operand_type(fc, &inst->operands[0]));
            emit_op(fc, WASM_OP_F32_DEMOTE_F64);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_BITCAST: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            WasmValType st = WASM_VAL_I32, dt = WASM_VAL_I32;
            (void)pir_type_to_wasm(src_ty, &st);
            (void)pir_type_to_wasm(inst->ty, &dt);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (st == WASM_VAL_F32 && dt == WASM_VAL_I32)      emit_op(fc, WASM_OP_I32_REINTERPRET_F32);
            else if (st == WASM_VAL_I32 && dt == WASM_VAL_F32) emit_op(fc, WASM_OP_F32_REINTERPRET_I32);
            else if (st == WASM_VAL_F64 && dt == WASM_VAL_I64) emit_op(fc, WASM_OP_I64_REINTERPRET_F64);
            else if (st == WASM_VAL_I64 && dt == WASM_VAL_F64) emit_op(fc, WASM_OP_F64_REINTERPRET_I64);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_PTRTOINT: {
            unsigned dbits = pir_int_bits(inst->ty);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            if (dbits == 64u) emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
            else emit_mask_subword(fc, dbits);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_INTTOPTR: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            unsigned sbits = pir_int_bits(src_ty);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (sbits == 64u) emit_op(fc, WASM_OP_I32_WRAP_I64);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_ADDRSPACECAST:
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_ALLOCA_PTR: {
            uint32_t off = fc->alloca_off[iid];
            if (off != UINT32_MAX) {
                emit_u32(fc, WASM_OP_LOCAL_GET, fc->fp_local);
                if (off > 0u) {
                    emit_i32_const(fc, (int32_t)off);
                    emit_op(fc, WASM_OP_I32_ADD);
                }
            } else {
                /* Dynamic alloca_ptr in non-entry block (keep $__stack_pointer 16-byte aligned) */
                uint32_t sz = (uint32_t)(inst->imm_u64 > 0u ? inst->imm_u64 : 1u);
                uint32_t al = inst->align > 0u ? inst->align : 1u;
                if (al < 16u) al = 16u;
                emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
                emit_i32_const(fc, (int32_t)sz);
                emit_op(fc, WASM_OP_I32_SUB);
                emit_i32_const(fc, (int32_t)(~(al - 1u)));
                emit_op(fc, WASM_OP_I32_AND);
                uint32_t tmp = wf_tmp_i32(fc, 0u);
                emit_u32(fc, WASM_OP_LOCAL_TEE, tmp);
                emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
                emit_u32(fc, WASM_OP_LOCAL_GET, tmp);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_ALLOCA_DYN: {
            uint32_t al  = inst->align > 0u ? inst->align : 16u;
            if (al < 16u) al = 16u;
            uint32_t tmp = wf_tmp_i32(fc, 0u);
            emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I32));
            if (pir_int_bits(inst->operands[0].type) == 64u) {
                emit_op(fc, WASM_OP_I32_WRAP_I64);
            }
            emit_op(fc, WASM_OP_I32_SUB);
            emit_i32_const(fc, (int32_t)(~(al - 1u)));
            emit_op(fc, WASM_OP_I32_AND);
            emit_u32(fc, WASM_OP_LOCAL_TEE, tmp);
            emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
            emit_u32(fc, WASM_OP_LOCAL_GET, tmp);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_STACKSAVE:
            emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_STACKRESTORE:
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
            return true;

        case PIR_OP_PTR_ADD:
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_operand(fc, &inst->operands[1], pir_type_scalar(PIR_SCALAR_I32));
            if (pir_int_bits(inst->operands[1].type) == 64u) {
                emit_op(fc, WASM_OP_I32_WRAP_I64);
            }
            emit_op(fc, WASM_OP_I32_ADD);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD:
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_load_typed(fc, inst->ty, inst->align, 0u);
            emit_store_result(fc, inst->results[0]);
            return true;

        case PIR_OP_STORE:
        case PIR_OP_ATOMIC_STORE:
            /* PIR: store val, ptr -> Wasm stack: [ptr, val] */
            emit_operand(fc, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_store_typed(fc, inst->ty, inst->align, 0u);
            return true;

        case PIR_OP_ATOMIC_RMW: {
            unsigned bits = pir_int_bits(inst->ty);
            uint32_t ptr_loc = wf_tmp_i32(fc, 0u);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_u32(fc, WASM_OP_LOCAL_TEE, ptr_loc);
            emit_load_typed(fc, inst->ty, bits / 8u, 0u);
            uint32_t old_loc = (bits == 64u) ? wf_tmp_i64(fc, 0u) : wf_tmp_i32(fc, 1u);
            emit_u32(fc, WASM_OP_LOCAL_SET, old_loc);

            /* Store updated value to *ptr */
            emit_u32(fc, WASM_OP_LOCAL_GET, ptr_loc);
            if (inst->rmw_op == PIR_RMW_XCHG) {
                emit_operand(fc, &inst->operands[1], inst->ty);
            } else {
                emit_u32(fc, WASM_OP_LOCAL_GET, old_loc);
                emit_operand(fc, &inst->operands[1], inst->ty);
                if (bits == 64u) {
                    switch (inst->rmw_op) {
                        case PIR_RMW_ADD: emit_op(fc, WASM_OP_I64_ADD); break;
                        case PIR_RMW_SUB: emit_op(fc, WASM_OP_I64_SUB); break;
                        case PIR_RMW_AND: emit_op(fc, WASM_OP_I64_AND); break;
                        case PIR_RMW_OR:  emit_op(fc, WASM_OP_I64_OR);  break;
                        case PIR_RMW_XOR: emit_op(fc, WASM_OP_I64_XOR); break;
                        case PIR_RMW_XCHG:
                        case PIR_RMW_NAND:
                        case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
                            emit_op(fc, WASM_OP_UNREACHABLE);
                            break;
                    }
                } else {
                    switch (inst->rmw_op) {
                        case PIR_RMW_ADD: emit_op(fc, WASM_OP_I32_ADD); break;
                        case PIR_RMW_SUB: emit_op(fc, WASM_OP_I32_SUB); break;
                        case PIR_RMW_AND: emit_op(fc, WASM_OP_I32_AND); break;
                        case PIR_RMW_OR:  emit_op(fc, WASM_OP_I32_OR);  break;
                        case PIR_RMW_XOR: emit_op(fc, WASM_OP_I32_XOR); break;
                        case PIR_RMW_XCHG:
                        case PIR_RMW_NAND:
                        case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
                            emit_op(fc, WASM_OP_UNREACHABLE);
                            break;
                    }
                    emit_mask_subword(fc, bits);
                }
            }
            emit_store_typed(fc, inst->ty, bits / 8u, 0u);

            emit_u32(fc, WASM_OP_LOCAL_GET, old_loc);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            unsigned bits = pir_int_bits(inst->ty);
            uint32_t ptr_loc = wf_tmp_i32(fc, 0u);
            uint32_t ok_loc  = wf_tmp_i32(fc, 1u);
            uint32_t old_loc = (bits == 64u) ? wf_tmp_i64(fc, 0u) : wf_tmp_i32(fc, 2u);

            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_u32(fc, WASM_OP_LOCAL_TEE, ptr_loc);
            emit_load_typed(fc, inst->ty, bits / 8u, 0u);
            emit_u32(fc, WASM_OP_LOCAL_TEE, old_loc);
            emit_operand(fc, &inst->operands[1], inst->ty);
            emit_op(fc, bits == 64u ? WASM_OP_I64_EQ : WASM_OP_I32_EQ);
            emit_u32(fc, WASM_OP_LOCAL_TEE, ok_loc);
            emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(fc, WASM_OP_LOCAL_GET, ptr_loc);
            emit_operand(fc, &inst->operands[2], inst->ty);
            emit_store_typed(fc, inst->ty, bits / 8u, 0u);
            emit_op(fc, WASM_OP_END);

            emit_u32(fc, WASM_OP_LOCAL_GET, old_loc);
            emit_store_result(fc, inst->results[0]);
            emit_u32(fc, WASM_OP_LOCAL_GET, ok_loc);
            emit_store_result(fc, inst->results[1]);
            return true;
        }

        case PIR_OP_FENCE:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return true;

        case PIR_OP_VA_START:
            /* Store trailing hidden vararg-buffer pointer into *ap */
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            if (fc->vararg_local != UINT32_MAX) {
                emit_u32(fc, WASM_OP_LOCAL_GET, fc->vararg_local);
            } else {
                emit_i32_const(fc, 0);
            }
            emit_mem(fc, WASM_OP_I32_STORE, 4u, 4u, 0u);
            return true;

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            emit_call_inst(fc, inst);
            return true;

        case PIR_OP_TRAP_IF:
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
            emit_trap_if_cond_on_stack(fc);
            return true;

        case PIR_OP_JMP:
            emit_edge_jump(fc, &inst->targets[0]);
            return true;

        case PIR_OP_BR:
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
            emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_VOID);
            fc->dispatch_depth++;
            emit_edge_jump(fc, &inst->targets[0]);
            emit_op(fc, WASM_OP_ELSE);
            emit_edge_jump(fc, &inst->targets[1]);
            fc->dispatch_depth--;
            emit_op(fc, WASM_OP_END);
            return true;

        case PIR_OP_SWITCH: {
            unsigned bits = pir_int_bits(inst->ty);
            PirSwitchPlan plan = pir_target_plan_switch(fc->lm->target, inst);
            bool any_eargs = (inst->targets[0].arg_count > 0u);
            for (uint32_t c = 0u; c < inst->switch_case_count && !any_eargs; ++c) {
                if (inst->switch_cases[c].target.arg_count > 0u) any_eargs = true;
            }
            if (plan.use_jtable && !any_eargs && bits <= 32u && plan.span > 0u && plan.span <= 1025u) {
                /* Emit O(1) dense i32 jump table in linear memory rodata */
                uint32_t span = (uint32_t)plan.span;
                uint32_t *jt_vals = (uint32_t *)malloc((size_t)span * sizeof(uint32_t));
                if (!jt_vals) abort();
                for (uint32_t k = 0u; k < span; ++k) jt_vals[k] = inst->targets[0].target;
                for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                    const PirSwitchCase *sc = &inst->switch_cases[c];
                    uint64_t idx = plan.use_signed
                                   ? (uint64_t)(pir_switch_case_s64(sc, inst->ty) - plan.min_val)
                                   : (pir_switch_case_u64(sc, inst->ty) - (uint64_t)plan.min_val);
                    if (idx < span) {
                        jt_vals[idx] = sc->target.target;
                    }
                }
                fc->lm->mem_cursor = align_up_u32(fc->lm->mem_cursor, 4u);
                uint32_t jt_addr = fc->lm->mem_cursor;
                uint8_t *jt_bytes = (uint8_t *)malloc((size_t)span * 4u);
                if (!jt_bytes) abort();
                for (uint32_t k = 0u; k < span; ++k) {
                    uint32_t v = jt_vals[k];
                    jt_bytes[k * 4u + 0u] = (uint8_t)(v & 0xFFu);
                    jt_bytes[k * 4u + 1u] = (uint8_t)((v >> 8u) & 0xFFu);
                    jt_bytes[k * 4u + 2u] = (uint8_t)((v >> 16u) & 0xFFu);
                    jt_bytes[k * 4u + 3u] = (uint8_t)((v >> 24u) & 0xFFu);
                }
                wasm_append_data(fc->lm->wm, jt_addr, jt_bytes, span * 4u);
                fc->lm->mem_cursor += span * 4u;
                free(jt_bytes);
                free(jt_vals);

                uint32_t idx_loc = wf_tmp_i32(fc, 0u);
                emit_operand(fc, &inst->operands[0], inst->ty);
                if (plan.use_signed && bits < 32u) emit_sext_subword_i32(fc, bits);
                if (plan.min_val != 0) {
                    emit_i32_const(fc, (int32_t)plan.min_val);
                    emit_op(fc, WASM_OP_I32_SUB);
                }
                emit_u32(fc, WASM_OP_LOCAL_TEE, idx_loc);
                emit_i32_const(fc, (int32_t)span);
                emit_op(fc, WASM_OP_I32_LT_U);
                emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_VOID);
                emit_u32(fc, WASM_OP_LOCAL_GET, idx_loc);
                emit_i32_const(fc, 2);
                emit_op(fc, WASM_OP_I32_SHL);
                emit_i32_const(fc, (int32_t)jt_addr);
                emit_op(fc, WASM_OP_I32_ADD);
                emit_mem(fc, WASM_OP_I32_LOAD, 4u, 4u, 0u);
                emit_u32(fc, WASM_OP_LOCAL_SET, fc->pc_local);
                emit_op(fc, WASM_OP_ELSE);
                emit_i32_const(fc, (int32_t)inst->targets[0].target);
                emit_u32(fc, WASM_OP_LOCAL_SET, fc->pc_local);
                emit_op(fc, WASM_OP_END);
                emit_u32(fc, WASM_OP_BR, fc->dispatch_depth);
                return true;
            }

            /* General fallback for any switch (including i64 or edge args): linear compare chain */
            uint32_t val_loc = (bits == 64u) ? wf_tmp_i64(fc, 0u) : wf_tmp_i32(fc, 0u);
            emit_operand(fc, &inst->operands[0], inst->ty);
            emit_u32(fc, WASM_OP_LOCAL_SET, val_loc);
            for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                const PirSwitchCase *sc = &inst->switch_cases[c];
                uint64_t lo = pir_switch_case_u64(sc, inst->ty);
                emit_u32(fc, WASM_OP_LOCAL_GET, val_loc);
                if (bits == 64u) {
                    emit_i64_const(fc, lo);
                    emit_op(fc, WASM_OP_I64_EQ);
                } else {
                    emit_i32_const(fc, (int32_t)(uint32_t)lo);
                    emit_op(fc, WASM_OP_I32_EQ);
                }
                emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_VOID);
                fc->dispatch_depth++;
                emit_edge_jump(fc, &sc->target);
                fc->dispatch_depth--;
                emit_op(fc, WASM_OP_END);
            }
            emit_edge_jump(fc, &inst->targets[0]);
            return true;
        }

        case PIR_OP_RET: {
            bool has_ret = !pir_type_is_void(fc->fn->ret_type);
            if (has_ret && inst->operand_count > 0u) {
                emit_operand(fc, &inst->operands[0], fc->fn->ret_type);
            }
            if (fc->uses_shadow_stack) {
                emit_u32(fc, WASM_OP_LOCAL_GET, fc->saved_sp_local);
                emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
            }
            emit_op(fc, WASM_OP_RETURN);
            return true;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit_op(fc, WASM_OP_UNREACHABLE);
            return true;

        /* HIR-only or pre-legalized opcodes that cannot appear in LIR for wasm32 */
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
        case PIR_OP_ADD_OVF_S:
        case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S:
        case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S:
        case PIR_OP_MUL_OVF_U:
        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_ADD_CARRY:
        case PIR_OP_SUB_BORROW:
        case PIR_OP_BITREV:
        case PIR_OP_FMIN:
        case PIR_OP_FMAX:
        case PIR_OP_FMA:
        case PIR_OP_ROUND:
        case PIR_OP_SPLAT:
        case PIR_OP_EXTRACT:
        case PIR_OP_INSERT:
        case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S:
        case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA:
        case PIR_OP_FIELD_PTR:
        case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY:
        case PIR_OP_MEMMOVE:
        case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG:
        case PIR_OP_VA_ARG_BUF:
        case PIR_OP_VA_COPY:
        case PIR_OP_VA_END:
        case PIR_OP_INVOKE:
        case PIR_OP_INVOKE_INDIRECT:
        case PIR_OP_RESUME:
        case PIR_OP_TAILCALL:
        case PIR_OP_TAILCALL_INDIRECT:
            pir_diag_error(fc->lm->diag, inst->src_line, 0u,
                           "wasm32: unlowered opcode %d reached backend", (int)inst->op);
            return false;
    }
    return false;
}

static bool emit_block_body(WasmFuncCtx *fc, uint32_t bid) {
    const PirBlock *blk = &fc->fn->blocks.data[bid];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        if (!emit_lir_inst(fc, blk->insts.data[j])) return false;
    }
    return true;
}

static bool block_branches_to_self(const PirFunction *fn, uint32_t bid) {
    if (bid >= fn->blocks.len) return false;
    const PirBlock *blk = &fn->blocks.data[bid];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_JMP) {
            if (ins->targets[0].target == bid) return true;
        } else if (ins->op == PIR_OP_BR || ins->op == PIR_OP_INVOKE ||
                   ins->op == PIR_OP_INVOKE_INDIRECT) {
            if (ins->targets[0].target == bid || ins->targets[1].target == bid) return true;
        } else if (ins->op == PIR_OP_SWITCH) {
            if (ins->targets[0].target == bid) return true;
            for (uint32_t k = 0u; k < ins->switch_case_count; ++k) {
                if (ins->switch_cases[k].target.target == bid) return true;
            }
        }
    }
    return false;
}

/* Recursively emit chunked binary-tree + leaf br_table dispatch over blocks [lo, hi).
 * Guarantees max Wasm control nesting depth <= 32 + ceil(log2(N / 32)) << 1000. */
static bool emit_dispatch_range(WasmFuncCtx *fc, uint32_t lo, uint32_t hi) {
    uint32_t count = hi - lo;
    if (count == 1u) {
        return emit_block_body(fc, lo);
    }
    if (count > 32u) {
        uint32_t mid = lo + count / 2u;
        emit_u32(fc, WASM_OP_LOCAL_GET, fc->pc_local);
        emit_i32_const(fc, (int32_t)mid);
        emit_op(fc, WASM_OP_I32_LT_U);
        emit_block_start(fc, WASM_OP_IF, WASM_BLOCK_VOID);
        fc->dispatch_depth++;
        if (!emit_dispatch_range(fc, lo, mid)) return false;
        emit_op(fc, WASM_OP_ELSE);
        if (!emit_dispatch_range(fc, mid, hi)) return false;
        fc->dispatch_depth--;
        emit_op(fc, WASM_OP_END);
        return true;
    }

    /* Leaf chunk (2 <= count <= 32): nested blocks + single br_table */
    for (uint32_t k = 0u; k < count; ++k) {
        emit_block_start(fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
        fc->dispatch_depth++;
    }
    emit_u32(fc, WASM_OP_LOCAL_GET, fc->pc_local);
    if (lo > 0u) {
        emit_i32_const(fc, (int32_t)lo);
        emit_op(fc, WASM_OP_I32_SUB);
    }
    WasmInst bt;
    memset(&bt, 0, sizeof(bt));
    bt.op              = WASM_OP_BR_TABLE;
    bt.br_target_count = count;
    bt.br_targets      = wasm_alloc_br_targets(fc->lm->wm, count);
    for (uint32_t k = 0u; k < count; ++k) bt.br_targets[k] = k;
    bt.imm_u32 = count - 1u;
    emit_inst(fc, bt);

    for (uint32_t k = 0u; k < count; ++k) {
        fc->dispatch_depth--;
        emit_op(fc, WASM_OP_END);
        if (!emit_block_body(fc, lo + k)) return false;
        /* Every PIR block ends with a terminator (jmp/br/switch/ret/trap/unreachable),
         * so fallthrough to the next block is unreachable. */
    }
    return true;
}

static bool lower_function(WasmLowerMod *lm, uint32_t fi, WasmFuncDef *wf) {
    const PirFunction *fn = &lm->mod->funcs.data[fi];
    WasmFuncCtx fc;
    memset(&fc, 0, sizeof(fc));
    fc.lm                = lm;
    fc.fn                = fn;
    fc.wf                = wf;
    fc.param_local_count = fn->param_count + (fn->is_variadic ? 1u : 0u);
    fc.fp_local          = UINT32_MAX;
    fc.saved_sp_local    = UINT32_MAX;
    fc.pc_local          = UINT32_MAX;
    fc.vararg_local      = fn->is_variadic ? fn->param_count : UINT32_MAX;
    for (uint32_t i = 0u; i < 4u; ++i) { fc.tmp_i32[i] = UINT32_MAX; fc.tmp_i64[i] = UINT32_MAX; }
    for (uint32_t i = 0u; i < 2u; ++i) { fc.tmp_f32[i] = UINT32_MAX; fc.tmp_f64[i] = UINT32_MAX; }

    fc.val_local  = (uint32_t *)malloc((size_t)(fn->values.len + 1u) * sizeof(uint32_t));
    fc.alloca_off = (uint32_t *)malloc((size_t)(fn->insts.len + 1u) * sizeof(uint32_t));
    if (!fc.val_local || !fc.alloca_off) abort();
    for (uint32_t v = 0u; v < fn->values.len; ++v) fc.val_local[v]  = UINT32_MAX;
    for (uint32_t i = 0u; i < fn->insts.len; ++i)  fc.alloca_off[i] = UINT32_MAX;

    /* 1. Map function parameters to Wasm locals 0..param_count-1 */
    for (uint32_t p = 0u; p < fn->param_count; ++p) {
        if (fn->params[p].val_id < fn->values.len) {
            fc.val_local[fn->params[p].val_id] = p;
        }
    }

    /* 2. Allocate Wasm locals for all non-parameter SSA values */
    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        if (fc.val_local[v] != UINT32_MAX) continue;
        if (pir_type_is_void(fn->values.data[v].type)) continue;
        WasmValType vt = WASM_VAL_I32;
        if (!pir_type_to_wasm(fn->values.data[v].type, &vt)) {
            pir_diag_error(lm->diag, fn->src_line, 0u,
                           "wasm32: unsupported SSA value type in function '@%s'", fn->name);
            free(fc.val_local);
            free(fc.alloca_off);
            return false;
        }
        fc.val_local[v] = wf_alloc_local(&fc, vt);
    }

    /* 3. Compute static entry-block alloca.ptr offsets & shadow-stack usage */
    bool has_dyn_sp = false;
    uint32_t max_static_align = 16u;
    if (fn->blocks.len > 0u) {
        const PirBlock *entry = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < entry->insts.len; ++j) {
            PirInstId iid = entry->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR) {
                uint32_t al = ins->align > 0u ? ins->align : 1u;
                uint32_t sz = (uint32_t)(ins->imm_u64 > 0u ? ins->imm_u64 : 1u);
                if (al > max_static_align) max_static_align = al;
                fc.static_frame_size = align_up_u32(fc.static_frame_size, al);
                fc.alloca_off[iid]   = fc.static_frame_size;
                fc.static_frame_size += sz;
            }
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_DYN || ins->op == PIR_OP_STACKSAVE ||
                ins->op == PIR_OP_STACKRESTORE ||
                (b > 0u && ins->op == PIR_OP_ALLOCA_PTR)) {
                has_dyn_sp = true;
            }
        }
    }
    if (fc.static_frame_size > 0u) {
        fc.static_frame_size = align_up_u32(fc.static_frame_size, max_static_align);
    }
    fc.uses_shadow_stack = (fc.static_frame_size > 0u || has_dyn_sp);
    if (fc.uses_shadow_stack) {
        fc.saved_sp_local = wf_alloc_local(&fc, WASM_VAL_I32);
        if (fc.static_frame_size > 0u) {
            fc.fp_local = wf_alloc_local(&fc, WASM_VAL_I32);
        }
    }
    bool need_dispatch = (fn->blocks.len > 1u) ||
                         (fn->blocks.len == 1u && block_branches_to_self(fn, 0u));
    if (need_dispatch) {
        fc.pc_local = wf_alloc_local(&fc, WASM_VAL_I32);
    }

    /* 4. Emit prologue: canonicalize i8/i16 params and allocate shadow-stack frame */
    for (uint32_t p = 0u; p < fn->param_count; ++p) {
        unsigned pbits = pir_int_bits(fn->params[p].type);
        if (fn->params[p].type.kind == PIR_TYPE_SCALAR && (pbits == 8u || pbits == 16u)) {
            emit_u32(&fc, WASM_OP_LOCAL_GET, p);
            emit_mask_subword(&fc, pbits);
            emit_u32(&fc, WASM_OP_LOCAL_SET, p);
        }
    }
    if (fc.uses_shadow_stack) {
        emit_u32(&fc, WASM_OP_GLOBAL_GET, lm->wm->sp_global_idx);
        emit_u32(&fc, WASM_OP_LOCAL_SET, fc.saved_sp_local);
        if (fc.static_frame_size > 0u) {
            emit_u32(&fc, WASM_OP_LOCAL_GET, fc.saved_sp_local);
            emit_i32_const(&fc, (int32_t)fc.static_frame_size);
            emit_op(&fc, WASM_OP_I32_SUB);
            if (max_static_align > 16u) {
                emit_i32_const(&fc, (int32_t)(~(max_static_align - 1u)));
                emit_op(&fc, WASM_OP_I32_AND);
            }
            emit_u32(&fc, WASM_OP_LOCAL_TEE, fc.fp_local);
            emit_u32(&fc, WASM_OP_GLOBAL_SET, lm->wm->sp_global_idx);
        }
    }

    /* 5. Emit CFG body */
    bool ok = true;
    if (fn->blocks.len == 0u) {
        emit_op(&fc, WASM_OP_UNREACHABLE);
    } else if (!need_dispatch) {
        fc.dispatch_depth = 0u;
        ok = emit_block_body(&fc, 0u);
    } else {
        /* pc_local is zero-initialized by Wasm (entry block = 0) */
        emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
        fc.dispatch_depth = 0u;
        ok = emit_dispatch_range(&fc, 0u, fn->blocks.len);
        emit_op(&fc, WASM_OP_END);
        emit_op(&fc, WASM_OP_UNREACHABLE);
    }

    free(fc.val_local);
    free(fc.alloca_off);
    return ok;
}

/* =========================================================================
 * Top-Level Module Lowering
 * ========================================================================= */

static void mark_sym_ref(WasmLowerMod *lm, const char *name, bool is_direct_call) {
    if (!name) return;
    uint32_t fi = find_func_id_by_name(lm->mod, name);
    if (fi != PIR_INVALID_ID) {
        lm->func_used[fi] = true;
        if (!is_direct_call) lm->func_addr_taken[fi] = true;
        return;
    }
    uint32_t gi = find_global_id_by_name(lm->mod, name);
    if (gi != PIR_INVALID_ID) {
        lm->global_used[gi] = true;
    }
}

static bool wasm_ensure_global_export_idx(WasmLowerMod *lm, uint32_t gi, uint32_t src_line,
                                          uint32_t *out_gidx) {
    if (lm->global_import_idx[gi] != UINT32_MAX) {
        *out_gidx = lm->global_import_idx[gi];
        return true;
    }
    const PirGlobal *g = &lm->mod->globals.data[gi];
    if (g->linkage == PIR_LINK_EXTERN) {
        pir_diag_error(lm->diag, src_line, 0u,
                       "wasm32: cannot export unresolved extern global '@%s'",
                       strip_raw_prefix(g->name));
        return false;
    }
    if (lm->global_wasm_idx[gi] == UINT32_MAX) {
        lm->global_wasm_idx[gi] = wasm_add_global_def(lm->wm, strip_raw_prefix(g->name),
                                                      WASM_VAL_I32, false,
                                                      (int32_t)lm->global_addr[gi]);
    }
    *out_gidx = lm->global_wasm_idx[gi];
    return true;
}

bool pir_wasm_lower_module(const PirModule *mod, const PirTargetSpec *target,
                           WasmModule *out_wm, PirDiag *diag) {
    memset(out_wm, 0, sizeof(*out_wm));
    WasmLowerMod lm;
    memset(&lm, 0, sizeof(lm));
    lm.mod        = mod;
    lm.target     = target;
    lm.wm         = out_wm;
    lm.diag       = diag;
    lm.mem_cursor = 1024u; /* Reserve 0x0000..0x03FF as NULL guard */

    lm.func_wasm_idx     = (uint32_t *)malloc((size_t)(mod->funcs.len + 1u) * sizeof(uint32_t));
    lm.func_type_idx     = (uint32_t *)malloc((size_t)(mod->funcs.len + 1u) * sizeof(uint32_t));
    lm.func_table_slot   = (uint32_t *)calloc((size_t)(mod->funcs.len + 1u), sizeof(uint32_t));
    lm.func_used         = (bool *)calloc((size_t)(mod->funcs.len + 1u), sizeof(bool));
    lm.func_addr_taken   = (bool *)calloc((size_t)(mod->funcs.len + 1u), sizeof(bool));
    lm.sig_type_idx      = (uint32_t *)malloc((size_t)(mod->sigs.len + 1u) * sizeof(uint32_t));
    lm.global_addr       = (uint32_t *)calloc((size_t)(mod->globals.len + 1u), sizeof(uint32_t));
    lm.global_used       = (bool *)calloc((size_t)(mod->globals.len + 1u), sizeof(bool));
    lm.global_import_idx = (uint32_t *)malloc((size_t)(mod->globals.len + 1u) * sizeof(uint32_t));
    lm.global_wasm_idx   = (uint32_t *)malloc((size_t)(mod->globals.len + 1u) * sizeof(uint32_t));
    if (!lm.func_wasm_idx || !lm.func_type_idx || !lm.func_table_slot ||
        !lm.func_used || !lm.func_addr_taken || !lm.sig_type_idx || !lm.global_addr ||
        !lm.global_used || !lm.global_import_idx || !lm.global_wasm_idx) {
        abort();
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        lm.func_wasm_idx[i] = UINT32_MAX;
        lm.func_type_idx[i] = UINT32_MAX;
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        lm.global_import_idx[i] = UINT32_MAX;
        lm.global_wasm_idx[i]   = UINT32_MAX;
    }

    /* Phase 1: Scan references to mark used externs and address-taken functions */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (fn->naked_asm != NULL) {
            pir_diag_error(diag, fn->src_line, 0u,
                           "wasm32: naked assembly functions are not supported ('@%s')", fn->name);
            goto fail;
        }
        lm.func_used[fi] = true;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_CALL_INDIRECT) {
                    out_wm->has_indirect_call = true;
                }
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    const PirOperand *op = &ins->operands[k];
                    if (op->kind == PIR_OPER_SYM) {
                        bool is_cal = (ins->op == PIR_OP_CALL && k == 0u);
                        mark_sym_ref(&lm, sym_operand_name(mod, op), is_cal);
                    }
                }
                for (uint32_t t = 0u; t < 2u; ++t) {
                    for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                        const PirOperand *op = &ins->targets[t].args[a];
                        if (op->kind == PIR_OPER_SYM) {
                            mark_sym_ref(&lm, sym_operand_name(mod, op), false);
                        }
                    }
                }
                for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                    const PirBranchTarget *bt = &ins->switch_cases[c].target;
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind == PIR_OPER_SYM) {
                            mark_sym_ref(&lm, sym_operand_name(mod, &bt->args[a]), false);
                        }
                    }
                }
            }
        }
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            const PirGlobalItem *it = &g->items[k];
            if (it->kind == PIR_GITEM_RELOC && it->sym_name) {
                mark_sym_ref(&lm, it->sym_name, false);
            } else if (it->kind == PIR_GITEM_REL32) {
                if (it->sym_name) mark_sym_ref(&lm, it->sym_name, false);
                if (it->rel_base) mark_sym_ref(&lm, it->rel_base, false);
            }
        }
    }
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (al->linkage != PIR_LINK_EXPORT && al->linkage != PIR_LINK_WEAK) continue;
        uint32_t gi = find_global_id_by_name(mod, al->target);
        if (gi != PIR_INVALID_ID) {
            lm.global_used[gi] = true;
        }
        uint32_t fi = find_func_id_by_name(mod, al->target);
        if (fi != PIR_INVALID_ID) {
            lm.func_used[fi] = true;
        }
    }

    /* Phase 2: Intern Wasm type signatures for all PirSigDefs and used functions */
    for (uint32_t si = 0u; si < mod->sigs.len; ++si) {
        const PirSigDef *sig = &mod->sigs.data[si];
        if (!intern_pir_sig(&lm, sig->params, sig->param_count, sig->is_variadic,
                            sig->ret_type, &lm.sig_type_idx[si], sig->src_line)) {
            goto fail;
        }
    }

    /* Phase 3: Register imported (extern) functions FIRST (Wasm index space requirement) */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined || !lm.func_used[fi]) continue;
        if (fn->is_weak_extern) continue; /* Weak undef resolves to NULL (0) */
        if (!intern_pir_sig(&lm, fn->params, fn->param_count, fn->is_variadic,
                            fn->ret_type, &lm.func_type_idx[fi], fn->src_line)) {
            goto fail;
        }
        if (out_wm->import_count == out_wm->import_cap) {
            uint32_t ncap = out_wm->import_cap ? (out_wm->import_cap * 2u) : 16u;
            WasmImportFunc *nd = (WasmImportFunc *)realloc(out_wm->imports,
                                                           (size_t)ncap * sizeof(WasmImportFunc));
            if (!nd) abort();
            out_wm->imports    = nd;
            out_wm->import_cap = ncap;
        }
        uint32_t widx = out_wm->import_count++;
        WasmImportFunc *imp = &out_wm->imports[widx];
        imp->mod_name   = "env";
        imp->field_name = strip_raw_prefix(fn->name);
        imp->type_idx   = lm.func_type_idx[fi];
        imp->func_idx   = widx;
        lm.func_wasm_idx[fi] = widx;
    }

    /* Phase 4: Register defined functions right after imports */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (!intern_pir_sig(&lm, fn->params, fn->param_count, fn->is_variadic,
                            fn->ret_type, &lm.func_type_idx[fi], fn->src_line)) {
            goto fail;
        }
        if (out_wm->func_count == out_wm->func_cap) {
            uint32_t ncap = out_wm->func_cap ? (out_wm->func_cap * 2u) : 16u;
            WasmFuncDef *nd = (WasmFuncDef *)realloc(out_wm->funcs,
                                                     (size_t)ncap * sizeof(WasmFuncDef));
            if (!nd) abort();
            out_wm->funcs    = nd;
            out_wm->func_cap = ncap;
        }
        uint32_t didx = out_wm->func_count++;
        WasmFuncDef *wf = &out_wm->funcs[didx];
        memset(wf, 0, sizeof(*wf));
        wf->name     = strip_raw_prefix(fn->name);
        wf->type_idx = lm.func_type_idx[fi];
        wf->func_idx = out_wm->import_count + didx;
        lm.func_wasm_idx[fi] = wf->func_idx;
    }

    /* Phase 5: Assign indirect function table slots (1-based; 0 = null) */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_CALL || ins->sig_id >= mod->sigs.len) continue;
                uint32_t cfi = find_func_id_by_name(mod, sym_operand_name(mod, &ins->operands[0]));
                if (cfi != PIR_INVALID_ID &&
                    lm.func_wasm_idx[cfi] != UINT32_MAX &&
                    lm.func_type_idx[cfi] != lm.sig_type_idx[ins->sig_id]) {
                    lm.func_addr_taken[cfi]   = true;
                    out_wm->has_indirect_call = true;
                }
            }
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (!lm.func_addr_taken[fi] || lm.func_wasm_idx[fi] == UINT32_MAX) continue;
        if (out_wm->table_func_count == out_wm->table_func_cap) {
            uint32_t ncap = out_wm->table_func_cap ? (out_wm->table_func_cap * 2u) : 16u;
            uint32_t *nd = (uint32_t *)realloc(out_wm->table_funcs, (size_t)ncap * sizeof(uint32_t));
            if (!nd) abort();
            out_wm->table_funcs    = nd;
            out_wm->table_func_cap = ncap;
        }
        uint32_t slot = 1u + out_wm->table_func_count;
        out_wm->table_funcs[out_wm->table_func_count++] = lm.func_wasm_idx[fi];
        lm.func_table_slot[fi] = slot;
    }

    /* Phase 6: Register imported extern globals, $__stack_pointer, layout & serialize defined globals */
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage != PIR_LINK_EXTERN || g->is_weak_extern || !lm.global_used[gi]) continue;
        if (out_wm->import_global_count == out_wm->import_global_cap) {
            uint32_t ncap = out_wm->import_global_cap ? (out_wm->import_global_cap * 2u) : 16u;
            WasmImportGlobal *nd = (WasmImportGlobal *)realloc(
                out_wm->import_globals, (size_t)ncap * sizeof(WasmImportGlobal));
            if (!nd) abort();
            out_wm->import_globals    = nd;
            out_wm->import_global_cap = ncap;
        }
        uint32_t gidx = out_wm->import_global_count++;
        WasmImportGlobal *ig = &out_wm->import_globals[gidx];
        ig->mod_name   = "env";
        ig->field_name = strip_raw_prefix(g->name);
        ig->val_type   = WASM_VAL_I32;
        ig->is_mutable = false;
        ig->global_idx = gidx;
        lm.global_import_idx[gi] = gidx;
    }
    /* Defined global 0 is always $__stack_pointer, right after imported globals. */
    out_wm->sp_global_idx = wasm_add_global_def(out_wm, "__stack_pointer", WASM_VAL_I32, true, 0);

    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) {
            lm.global_addr[gi] = 0u;
            continue;
        }
        uint32_t al = g->align;
        if (al == 0u) {
            if (g->has_type) {
                PirTypeLayout ly = pir_type_layout(mod, target, g->type);
                al = ly.align > 0u ? ly.align : 1u;
            } else {
                al = 1u;
            }
        }
        uint32_t sz = wasm_compute_global_bytes(mod, target, g);
        lm.mem_cursor      = align_up_u32(lm.mem_cursor, al);
        lm.global_addr[gi] = lm.mem_cursor;
        lm.mem_cursor     += sz;
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        if (!serialize_global(&lm, g, lm.global_addr[gi])) goto fail;
    }

    /* Phase 7: Lower all defined function bodies (may append rodata jump tables) */
    {
        uint32_t didx = 0u;
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            if (!mod->funcs.data[fi].is_defined) continue;
            if (!lower_function(&lm, fi, &out_wm->funcs[didx])) goto fail;
            didx++;
        }
    }

    /* Phase 8: Exports (memory, exported/weak functions & data globals, exported aliases) */
    if (!wasm_add_export(out_wm, diag, "memory", WASM_EXPORT_MEMORY, 0u, 0u)) goto fail;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (fn->linkage == PIR_LINK_EXPORT || fn->linkage == PIR_LINK_WEAK) {
            if (!wasm_add_export(out_wm, diag, fn->name, WASM_EXPORT_FUNC,
                                 lm.func_wasm_idx[fi], fn->src_line)) {
                goto fail;
            }
        }
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        if (g->linkage == PIR_LINK_EXPORT || g->linkage == PIR_LINK_WEAK) {
            uint32_t gidx = 0u;
            if (!wasm_ensure_global_export_idx(&lm, gi, g->src_line, &gidx)) goto fail;
            if (!wasm_add_export(out_wm, diag, g->name, WASM_EXPORT_GLOBAL, gidx, g->src_line)) {
                goto fail;
            }
        }
    }
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (al->linkage != PIR_LINK_EXPORT && al->linkage != PIR_LINK_WEAK) continue;
        uint32_t fi = find_func_id_by_name(mod, al->target);
        if (fi != PIR_INVALID_ID) {
            if (lm.func_wasm_idx[fi] == UINT32_MAX) {
                pir_diag_error(diag, al->src_line, 0u,
                               "wasm32: cannot export alias '@%s' to unresolved function '@%s'",
                               strip_raw_prefix(al->name), strip_raw_prefix(al->target));
                goto fail;
            }
            if (!wasm_add_export(out_wm, diag, al->name, WASM_EXPORT_FUNC,
                                 lm.func_wasm_idx[fi], al->src_line)) {
                goto fail;
            }
            continue;
        }
        uint32_t gi = find_global_id_by_name(mod, al->target);
        if (gi != PIR_INVALID_ID) {
            uint32_t gidx = 0u;
            if (!wasm_ensure_global_export_idx(&lm, gi, al->src_line, &gidx)) goto fail;
            if (!wasm_add_export(out_wm, diag, al->name, WASM_EXPORT_GLOBAL, gidx, al->src_line)) {
                goto fail;
            }
            continue;
        }
        pir_diag_error(diag, al->src_line, 0u,
                       "wasm32: exported alias '@%s' targets undefined symbol '@%s'",
                       strip_raw_prefix(al->name), strip_raw_prefix(al->target));
        goto fail;
    }

    /* Phase 9: Finalize linear memory pages and shadow-stack top (1 MiB stack above data) */
    out_wm->data_end             = align_up_u32(lm.mem_cursor, 16u);
    uint32_t stack_bytes         = 1024u * 1024u; /* 1 MiB shadow stack */
    out_wm->stack_top            = align_up_u32(out_wm->data_end + stack_bytes, 16u);
    out_wm->globals[0].init_i32  = (int32_t)out_wm->stack_top;
    out_wm->init_mem_pages       = (out_wm->stack_top + 65535u) / 65536u;
    if (out_wm->init_mem_pages < 1u) out_wm->init_mem_pages = 1u;

    free(lm.func_wasm_idx);
    free(lm.func_type_idx);
    free(lm.func_table_slot);
    free(lm.func_used);
    free(lm.func_addr_taken);
    free(lm.sig_type_idx);
    free(lm.global_addr);
    free(lm.global_used);
    free(lm.global_import_idx);
    free(lm.global_wasm_idx);
    return true;

fail:
    free(lm.func_wasm_idx);
    free(lm.func_type_idx);
    free(lm.func_table_slot);
    free(lm.func_used);
    free(lm.func_addr_taken);
    free(lm.sig_type_idx);
    free(lm.global_addr);
    free(lm.global_used);
    free(lm.global_import_idx);
    free(lm.global_wasm_idx);
    wasm_module_destroy(out_wm);
    return false;
}
