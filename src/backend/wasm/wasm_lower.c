/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PIR LIR -> Structured WebAssembly IR Lowering
 * Supports wasm32-unknown-unknown, wasm32-unknown-wasi,
 *          wasm64-unknown-unknown, wasm64-unknown-wasi (Memory64 + WASI preview1).
 *
 * Memory map (linear memory, 64 KiB pages):
 *   0x0000 .. 0x03FF      : NULL guard region (unused)
 *   0x0400 .. data_end    : Static globals (rodata, data, bss, tls, switch tables)
 *   data_end .. stack_top : Shadow stack (1 MiB default, downward growing)
 *   stack_top ..          : WASI bump heap (upward growing via memory.grow, if used)
 *
 * Wasm Global ($__stack_pointer): mutable i32 (wasm32) or i64 (wasm64), init = stack_top.
 * Indirect function table (funcref, always table32): slot 0 = null, slots 1..K = addr-taken funcs.
 *
 * Canonical sub-word invariant:
 *   All i8 and i16 SSA values live in Wasm i32 locals in zero-extended canonical
 *   form (0..0xFF and 0..0xFFFF). Signed ops sign-extend inputs via shift-left/sar
 *   and re-mask outputs.
 */

#include "backend/isel_common.h"
#include "backend/wasm/wasm_ir.h"
#include "common/symset.h"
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
    return (uint32_t)pir_frame_align_up_u64((uint64_t)v, (uint64_t)al);
}

static inline WasmValType ptr_val_type(bool is_mem64) {
    return is_mem64 ? WASM_VAL_I64 : WASM_VAL_I32;
}

static inline uint32_t ptr_bytes_of(bool is_mem64) {
    return is_mem64 ? 8u : 4u;
}

static inline const char *wasm_arch_tag(bool is_mem64) {
    return is_mem64 ? "wasm64" : "wasm32";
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
                                    bool is_mutable, int64_t init_val) {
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
    gd->init_val   = init_val;
    gd->global_idx = wm->import_global_count + didx;
    return gd->global_idx;
}

static void wasm_append_data(WasmModule *wm, uint64_t mem_offset, const uint8_t *bytes, uint32_t len) {
    if (len == 0u) return;
    /* Coalesce with previous data segment if contiguous or separated by <= 32 zero bytes. */
    if (wm->data_seg_count > 0u) {
        WasmDataSeg *prev = &wm->data_segs[wm->data_seg_count - 1u];
        uint64_t prev_end = prev->mem_offset + (uint64_t)prev->len;
        if (mem_offset >= prev_end && (mem_offset - prev_end) <= 32u) {
            uint32_t gap = (uint32_t)(mem_offset - prev_end);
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

static bool pir_type_to_wasm(PirType ty, bool is_mem64, WasmValType *out) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:
        case PIR_SCALAR_I16:
        case PIR_SCALAR_I32:
            *out = WASM_VAL_I32;
            return true;
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            *out = is_mem64 ? WASM_VAL_I64 : WASM_VAL_I32;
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

static unsigned pir_int_bits(PirType ty, bool is_mem64) {
    if (ty.kind != PIR_TYPE_SCALAR) return 32u;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:   return 8u;
        case PIR_SCALAR_I16:  return 16u;
        case PIR_SCALAR_I32:  return 32u;
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return is_mem64 ? 64u : 32u;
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
 * WASI Preview 1 Import & Built-In Shim Classification
 * ========================================================================= */

typedef enum {
    WASI_IMP_FD_WRITE = 0,     /* (i32, i32, i32, i32) -> i32 */
    WASI_IMP_PROC_EXIT,        /* (i32) -> () */
    WASI_IMP_FD_READ,          /* (i32, i32, i32, i32) -> i32 */
    WASI_IMP_FD_CLOSE,         /* (i32) -> i32 */
    WASI_IMP_CLOCK_TIME_GET,   /* (i32, i64, i32) -> i32 */
    WASI_IMP_ARGS_SIZES_GET,   /* (i32, i32) -> i32 */
    WASI_IMP_ARGS_GET,         /* (i32, i32) -> i32 */
    WASI_IMP_COUNT
} WasiImportKind;

typedef enum {
    WASI_SHIM_NONE = 0,
    WASI_SHIM_WRAP_WASI_IMP,
    WASI_SHIM_PUTCHAR,
    WASI_SHIM_PUTS,
    WASI_SHIM_WRITE,
    WASI_SHIM_PUTI64,
    WASI_SHIM_EXIT,
    WASI_SHIM_ABORT,
    WASI_SHIM_MALLOC,
    WASI_SHIM_CALLOC,
    WASI_SHIM_REALLOC,
    WASI_SHIM_FREE,
    WASI_SHIM_MEMCPY,
    WASI_SHIM_MEMSET,
    WASI_SHIM_MEMCMP,
    WASI_SHIM_STRLEN,
    WASI_SHIM_STRCMP,
    WASI_SHIM_STRNCMP,
    WASI_SHIM_STRCPY,
    WASI_SHIM_CLOCK_MONO_NS,
    WASI_SHIM_CLOCK_WALL_NS
} WasiShimKind;

typedef struct {
    const char  *name;
    uint32_t     param_count;
    WasmValType  params[4];
    bool         has_result;
    WasmValType  result;
} WasiImportDesc;

static const WasiImportDesc WASI_IMPORTS[WASI_IMP_COUNT] = {
    { "fd_write",       4u, { WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32 }, true,  WASM_VAL_I32 },
    { "proc_exit",      1u, { WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32 }, false, WASM_VAL_I32 },
    { "fd_read",        4u, { WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32 }, true,  WASM_VAL_I32 },
    { "fd_close",       1u, { WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32 }, true,  WASM_VAL_I32 },
    { "clock_time_get", 3u, { WASM_VAL_I32, WASM_VAL_I64, WASM_VAL_I32, WASM_VAL_I32 }, true,  WASM_VAL_I32 },
    { "args_sizes_get", 2u, { WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32 }, true,  WASM_VAL_I32 },
    { "args_get",       2u, { WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32, WASM_VAL_I32 }, true,  WASM_VAL_I32 },
};

/* =========================================================================
 * Module-Level Symbol Table & Layout State
 * ========================================================================= */

typedef struct {
    const PirModule     *mod;
    const PirTargetSpec *target;
    WasmModule          *wm;
    PirDiag             *diag;
    bool                 is_mem64;
    bool                 is_wasi;

    uint32_t *func_wasm_idx;    /* PirFuncId -> Wasm func index (UINT32_MAX if unmapped) */
    uint32_t *func_type_idx;    /* PirFuncId -> Wasm type index */
    uint32_t *func_table_slot;  /* PirFuncId -> 1-based funcref table slot (0 = none) */
    bool     *func_used;
    bool     *func_addr_taken;
    int      *func_wasi_imp;    /* PirFuncId -> WasiImportKind (direct or wrapped), or -1 */
    uint8_t  *func_wasi_shim;   /* PirFuncId -> WasiShimKind */
    uint32_t *func_shim_def_idx;/* PirFuncId -> index in wm->funcs[] for synthesized shim */

    bool      wasi_imp_needed[WASI_IMP_COUNT];
    uint32_t  wasi_imp_func_idx[WASI_IMP_COUNT];
    bool      need_wasi_alloc;
    uint32_t  wasi_alloc_func_idx;
    uint32_t  wasi_alloc_def_idx;
    uint32_t  heap_def_idx;     /* index in wm->globals[] for $__heap_ptr */
    bool      need_wasi_start;
    uint32_t  wasi_main_fi;
    uint32_t  wasi_start_func_idx;
    uint32_t  wasi_start_def_idx;

    uint32_t *sig_type_idx;     /* PirSigId -> Wasm type index */
    uint64_t *global_addr;      /* PirGlobalId -> linear memory address (0 for weak undef / extern) */
    bool     *global_used;      /* PirGlobalId -> referenced by code, data, or exported alias */
    uint32_t *global_import_idx;/* PirGlobalId -> Wasm imported global index (UINT32_MAX if none) */
    uint32_t *global_wasm_idx;  /* PirGlobalId -> Wasm defined global index for export (UINT32_MAX if none) */
    uint64_t  mem_cursor;

    PirSymMap alias_map;        /* alias name -> index in mod->aliases.data */
    PirSymMap func_map;         /* func name -> PirFuncId */
    PirSymMap global_map;       /* global name -> PirGlobalId */
    PirSymMap export_map;       /* stripped export name -> index in wm->exports */
} WasmLowerMod;

static void wasm_lower_mod_destroy(WasmLowerMod *lm) {
    free(lm->func_wasm_idx);
    free(lm->func_type_idx);
    free(lm->func_table_slot);
    free(lm->func_used);
    free(lm->func_addr_taken);
    free(lm->func_wasi_imp);
    free(lm->func_wasi_shim);
    free(lm->func_shim_def_idx);
    free(lm->sig_type_idx);
    free(lm->global_addr);
    free(lm->global_used);
    free(lm->global_import_idx);
    free(lm->global_wasm_idx);
    pir_symmap_destroy(&lm->alias_map);
    pir_symmap_destroy(&lm->func_map);
    pir_symmap_destroy(&lm->global_map);
    pir_symmap_destroy(&lm->export_map);
}

static bool wasm_add_export(WasmLowerMod *lm, const char *name,
                            WasmExportKind kind, uint32_t index, uint32_t src_line) {
    WasmModule *wm = lm->wm;
    const char *clean = strip_raw_prefix(name);
    uint32_t existing = 0u;
    if (pir_symmap_get(&lm->export_map, clean, &existing)) {
        if (wm->exports[existing].kind == kind && wm->exports[existing].index == index) {
            return true;
        }
        pir_diag_error(lm->diag, src_line, 0u,
                       "%s: export name '%s' conflicts with existing export",
                       wasm_arch_tag(wm->is_mem64), clean);
        return false;
    }
    if (wm->export_count == wm->export_cap) {
        uint32_t ncap = wm->export_cap ? (wm->export_cap * 2u) : 16u;
        WasmExport *nd = (WasmExport *)realloc(wm->exports, (size_t)ncap * sizeof(WasmExport));
        if (!nd) abort();
        wm->exports    = nd;
        wm->export_cap = ncap;
    }
    uint32_t eidx = wm->export_count++;
    WasmExport *e = &wm->exports[eidx];
    e->name  = clean;
    e->kind  = kind;
    e->index = index;
    pir_symmap_put_if_absent(&lm->export_map, clean, eidx);
    return true;
}

static const char *resolve_alias_name(const WasmLowerMod *lm, const char *name) {
    const char *cur = name;
    for (uint32_t depth = 0u; depth <= 16u && cur; ++depth) {
        uint32_t ai = 0u;
        if (!pir_symmap_get(&lm->alias_map, cur, &ai)) break;
        const char *next = lm->mod->aliases.data[ai].target;
        if (!next) break;
        cur = next;
    }
    return cur;
}

static uint32_t find_func_id_by_name(const WasmLowerMod *lm, const char *name) {
    const char *res = resolve_alias_name(lm, name);
    uint32_t fi = 0u;
    if (res && pir_symmap_get(&lm->func_map, res, &fi)) return fi;
    return PIR_INVALID_ID;
}

static uint32_t find_global_id_by_name(const WasmLowerMod *lm, const char *name) {
    const char *res = resolve_alias_name(lm, name);
    uint32_t gi = 0u;
    if (res && pir_symmap_get(&lm->global_map, res, &gi)) return gi;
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
                                    uint32_t src_line, uint64_t *out_addr) {
    uint32_t gi = name ? find_global_id_by_name(lm, name) : PIR_INVALID_ID;
    if (gi != PIR_INVALID_ID) {
        const PirGlobal *tg = &lm->mod->globals.data[gi];
        if (lm->global_import_idx[gi] != UINT32_MAX ||
            (tg->linkage == PIR_LINK_EXTERN && !tg->is_weak_extern)) {
            pir_diag_error(lm->diag, src_line, 0u,
                           "%s: static data relocation cannot reference imported extern global '@%s'",
                           wasm_arch_tag(lm->is_mem64), strip_raw_prefix(tg->name));
            return false;
        }
        *out_addr = lm->global_addr[gi] + (uint64_t)offset;
        return true;
    }
    uint32_t fi = name ? find_func_id_by_name(lm, name) : PIR_INVALID_ID;
    if (fi != PIR_INVALID_ID) {
        *out_addr = (uint64_t)lm->func_table_slot[fi] + (uint64_t)offset;
        return true;
    }
    *out_addr = (uint64_t)offset;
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
                       ? (pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u) : 1u;
                break;
            case PIR_GITEM_FLOAT:
                tot += (gi->item_scalar != PIR_SCALAR_VOID)
                       ? (pir_scalar_bits(gi->item_scalar, target->ptr_bytes) / 8u) : 8u;
                break;
            case PIR_GITEM_RELOC: tot += target->ptr_bytes; break;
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
        uint64_t a = 0u;
        if (!resolve_static_sym_addr(lm, gi->sym_name, gi->sym_offset, src_line, &a)) {
            return false;
        }
        buf_push_le(buf, len, cap, a, lm->target->ptr_bytes);
    } else if (gi->kind == PIR_GITEM_ZERO) {
        buf_push_zeros(buf, len, cap, gi->len > 0u ? (uint32_t)gi->len : sz);
    }
    return true;
}

static bool serialize_global(const WasmLowerMod *lm, const PirGlobal *g, uint64_t addr) {
    if (pir_global_is_all_zero(g)) return true;
    uint8_t *buf = NULL;
    uint32_t len = 0u, cap = 0u;
    bool ok = true;
    if (g->has_type && g->type.kind == PIR_TYPE_VECTOR) {
        PirScalarType elem = pir_vec_elem_scalar(g->type.u.vec);
        uint32_t lanes = pir_vec_lanes(g->type.u.vec);
        uint32_t esz = pir_scalar_bits(elem, lm->target->ptr_bytes) / 8u;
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
                        uint32_t sz = pir_scalar_bits(gi->item_scalar, lm->target->ptr_bytes) / 8u;
                        ok = serialize_scalar_item(lm, gi->item_scalar, sz, gi, g->src_line, &buf, &len, &cap);
                    } else {
                        uint8_t bv = (uint8_t)(gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo);
                        buf_push_u8(&buf, &len, &cap, bv);
                    }
                    break;
                case PIR_GITEM_FLOAT:
                    if (gi->item_scalar != PIR_SCALAR_VOID) {
                        uint32_t sz = pir_scalar_bits(gi->item_scalar, lm->target->ptr_bytes) / 8u;
                        ok = serialize_scalar_item(lm, gi->item_scalar, sz, gi, g->src_line, &buf, &len, &cap);
                    } else {
                        buf_push_le(&buf, &len, &cap, gi->float_bits, 8u);
                    }
                    break;
                case PIR_GITEM_RELOC: {
                    uint64_t a = 0u;
                    ok = resolve_static_sym_addr(lm, gi->sym_name, gi->sym_offset, g->src_line, &a);
                    if (ok) buf_push_le(&buf, &len, &cap, a, lm->target->ptr_bytes);
                    break;
                }
                case PIR_GITEM_REL32: {
                    uint64_t a = 0u, b = 0u;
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
        if (!pir_type_to_wasm(params[i].type, lm->is_mem64, &wparams[i])) {
            free(wparams);
            pir_diag_error(lm->diag, src_line, 0u,
                           "%s: unsupported parameter type in signature",
                           wasm_arch_tag(lm->is_mem64));
            return false;
        }
    }
    if (is_variadic) {
        wparams[param_count] = ptr_val_type(lm->is_mem64); /* Trailing pointer to packed vararg buffer */
    }
    bool has_res = !pir_type_is_void(ret_type);
    WasmValType res = WASM_VAL_I32;
    if (has_res && !pir_type_to_wasm(ret_type, lm->is_mem64, &res)) {
        free(wparams);
        pir_diag_error(lm->diag, src_line, 0u,
                       "%s: unsupported return type in signature",
                       wasm_arch_tag(lm->is_mem64));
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

static uint32_t wf_tmp_ptr(WasmFuncCtx *fc, uint32_t slot) {
    return fc->lm->is_mem64 ? wf_tmp_i64(fc, slot) : wf_tmp_i32(fc, slot);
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
                     uint64_t offset) {
    uint32_t eff = pir_align > 0u ? pir_align : natural_bytes;
    if (eff > natural_bytes) eff = natural_bytes;
    uint32_t log2_al = 0u;
    while ((1u << (log2_al + 1u)) <= eff) log2_al++;
    WasmInst wi;
    memset(&wi, 0, sizeof(wi));
    wi.op         = op;
    wi.mem_align  = log2_al;
    wi.mem_offset = offset;
    emit_inst(fc, wi);
}

static void emit_ptr_const(WasmFuncCtx *fc, uint64_t v) {
    if (fc->lm->is_mem64) emit_i64_const(fc, v);
    else                  emit_i32_const(fc, (int32_t)(uint32_t)v);
}

static void emit_ptr_op(WasmFuncCtx *fc, WasmOp op32, WasmOp op64) {
    emit_op(fc, fc->lm->is_mem64 ? op64 : op32);
}

static void emit_ptr_load(WasmFuncCtx *fc, uint32_t align, uint64_t offset) {
    if (fc->lm->is_mem64) emit_mem(fc, WASM_OP_I64_LOAD, align, 8u, offset);
    else                  emit_mem(fc, WASM_OP_I32_LOAD, align, 4u, offset);
}

static void emit_ptr_store(WasmFuncCtx *fc, uint32_t align, uint64_t offset) {
    if (fc->lm->is_mem64) emit_mem(fc, WASM_OP_I64_STORE, align, 8u, offset);
    else                  emit_mem(fc, WASM_OP_I32_STORE, align, 4u, offset);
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

static void emit_load_typed(WasmFuncCtx *fc, PirType ty, uint32_t align, uint64_t offset) {
    if (ty.kind != PIR_TYPE_SCALAR) {
        emit_ptr_load(fc, align, offset);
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
            emit_mem(fc, WASM_OP_I32_LOAD, align, 4u, offset);
            break;
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            emit_ptr_load(fc, align, offset);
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

static void emit_store_typed(WasmFuncCtx *fc, PirType ty, uint32_t align, uint64_t offset) {
    if (ty.kind != PIR_TYPE_SCALAR) {
        emit_ptr_store(fc, align, offset);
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
            emit_mem(fc, WASM_OP_I32_STORE, align, 4u, offset);
            break;
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            emit_ptr_store(fc, align, offset);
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
    uint32_t gi = name ? find_global_id_by_name(fc->lm, name) : PIR_INVALID_ID;
    if (gi != PIR_INVALID_ID) {
        uint32_t imp_idx = fc->lm->global_import_idx[gi];
        if (imp_idx != UINT32_MAX) {
            emit_u32(fc, WASM_OP_GLOBAL_GET, imp_idx);
            if (offset != 0) {
                emit_ptr_const(fc, (uint64_t)offset);
                emit_ptr_op(fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            }
            return;
        }
        uint64_t addr = fc->lm->global_addr[gi] + (uint64_t)offset;
        emit_ptr_const(fc, addr);
        return;
    }
    uint32_t fi = name ? find_func_id_by_name(fc->lm, name) : PIR_INVALID_ID;
    if (fi != PIR_INVALID_ID) {
        uint64_t addr = (uint64_t)fc->lm->func_table_slot[fi] + (uint64_t)offset;
        emit_ptr_const(fc, addr);
        return;
    }
    emit_ptr_const(fc, (uint64_t)offset);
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
            unsigned bits = pir_int_bits(ty, fc->lm->is_mem64);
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
            (void)pir_type_to_wasm(ty, fc->lm->is_mem64, &vt);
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
    unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
    unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
    unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
    unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
    unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
    unsigned dbits = pir_int_bits(inst->ty, fc->lm->is_mem64);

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
        uint32_t fi = find_func_id_by_name(fc->lm, sym_operand_name(fc->lm->mod, &inst->operands[0]));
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
    bool is_mem64 = fc->lm->is_mem64;
    uint32_t slot_sz     = is_mem64 ? 8u : 4u;
    uint32_t va_buf_size = 0u;
    uint32_t va_buf_loc  = UINT32_MAX;
    uint32_t va_sp_save  = UINT32_MAX;
    if (is_variadic && nargs > fixed_count) {
        for (uint32_t k = fixed_count; k < nargs; ++k) {
            PirType aty = inst->operands[1u + k].type;
            uint32_t sz = (is_mem64 || pir_int_bits(aty, is_mem64) == 64u ||
                           (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F64))
                          ? 8u : 4u;
            va_buf_size += sz;
        }
        va_buf_size = align_up_u32(va_buf_size, 16u);
        va_sp_save  = wf_tmp_ptr(fc, 2u);
        va_buf_loc  = wf_tmp_ptr(fc, 3u);
        /* Save current SP and allocate vararg buffer */
        emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
        emit_u32(fc, WASM_OP_LOCAL_TEE, va_sp_save);
        emit_ptr_const(fc, (uint64_t)va_buf_size);
        emit_ptr_op(fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
        emit_u32(fc, WASM_OP_LOCAL_TEE, va_buf_loc);
        emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);

        uint32_t off = 0u;
        for (uint32_t k = fixed_count; k < nargs; ++k) {
            const PirOperand *aop = &inst->operands[1u + k];
            PirType aty = aop->type;
            WasmValType wvt = WASM_VAL_I32;
            (void)pir_type_to_wasm(aty, is_mem64, &wvt);
            emit_u32(fc, WASM_OP_LOCAL_GET, va_buf_loc);
            emit_operand(fc, aop, aty);
            if (wvt == WASM_VAL_I64) {
                emit_mem(fc, WASM_OP_I64_STORE, slot_sz, 8u, (uint64_t)off);
                off += 8u;
            } else if (wvt == WASM_VAL_F64) {
                emit_mem(fc, WASM_OP_F64_STORE, slot_sz, 8u, (uint64_t)off);
                off += 8u;
            } else if (wvt == WASM_VAL_F32) {
                emit_mem(fc, WASM_OP_F32_STORE, 4u, 4u, (uint64_t)off);
                off += slot_sz;
            } else {
                if (is_mem64) {
                    emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
                    emit_mem(fc, WASM_OP_I64_STORE, 8u, 8u, (uint64_t)off);
                    off += 8u;
                } else {
                    emit_mem(fc, WASM_OP_I32_STORE, 4u, 4u, (uint64_t)off);
                    off += 4u;
                }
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
            emit_ptr_const(fc, 0u);
        }
    }

    /* Emit call or call_indirect (funcref table is always 32-bit even in Memory64) */
    if (!is_indirect && !via_sig_mismatch_indirect) {
        emit_u32(fc, WASM_OP_CALL, wasm_callee_idx);
    } else if (via_sig_mismatch_indirect) {
        emit_i32_const(fc, (int32_t)callee_table_slot);
        emit_u32(fc, WASM_OP_CALL_INDIRECT, wasm_sig_idx);
    } else {
        emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
        if (is_mem64) {
            /* Clamp i64 fn ptrs > 0xFFFFFFFF to 0 so bogus high bits trap on null slot 0 */
            uint32_t fn_loc = wf_tmp_i64(fc, 0u);
            emit_u32(fc, WASM_OP_LOCAL_TEE, fn_loc);
            emit_op(fc, WASM_OP_I32_WRAP_I64);
            emit_i32_const(fc, 0);
            emit_u32(fc, WASM_OP_LOCAL_GET, fn_loc);
            emit_i64_const(fc, UINT64_C(0xFFFFFFFF));
            emit_op(fc, WASM_OP_I64_LE_U);
            emit_op(fc, WASM_OP_SELECT);
        }
        emit_u32(fc, WASM_OP_CALL_INDIRECT, wasm_sig_idx);
    }

    /* Store or drop return value, masking sub-word i8/i16 returns */
    if (!pir_type_is_void(ret_ty)) {
        unsigned rbits = pir_int_bits(ret_ty, is_mem64);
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
            unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
            unsigned sbits = pir_int_bits(src_ty, fc->lm->is_mem64);
            unsigned dbits = pir_int_bits(inst->ty, fc->lm->is_mem64);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (sbits < 64u && dbits == 64u) {
                emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_SEXT: {
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            unsigned sbits = pir_int_bits(src_ty, fc->lm->is_mem64);
            unsigned dbits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
            unsigned sbits = pir_int_bits(src_ty, fc->lm->is_mem64);
            unsigned dbits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
            unsigned sbits = pir_int_bits(src_ty, fc->lm->is_mem64);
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
            (void)pir_type_to_wasm(src_ty, fc->lm->is_mem64, &st);
            (void)pir_type_to_wasm(inst->ty, fc->lm->is_mem64, &dt);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (st == WASM_VAL_F32 && dt == WASM_VAL_I32)      emit_op(fc, WASM_OP_I32_REINTERPRET_F32);
            else if (st == WASM_VAL_I32 && dt == WASM_VAL_F32) emit_op(fc, WASM_OP_F32_REINTERPRET_I32);
            else if (st == WASM_VAL_F64 && dt == WASM_VAL_I64) emit_op(fc, WASM_OP_I64_REINTERPRET_F64);
            else if (st == WASM_VAL_I64 && dt == WASM_VAL_F64) emit_op(fc, WASM_OP_F64_REINTERPRET_I64);
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_PTRTOINT: {
            bool is_mem64 = fc->lm->is_mem64;
            unsigned dbits = pir_int_bits(inst->ty, is_mem64);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            if (is_mem64) {
                if (dbits < 64u) {
                    emit_op(fc, WASM_OP_I32_WRAP_I64);
                    emit_mask_subword(fc, dbits);
                }
            } else {
                if (dbits == 64u) emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
                else emit_mask_subword(fc, dbits);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_INTTOPTR: {
            bool is_mem64 = fc->lm->is_mem64;
            PirType src_ty = operand_type(fc, &inst->operands[0]);
            unsigned sbits = pir_int_bits(src_ty, is_mem64);
            emit_operand(fc, &inst->operands[0], src_ty);
            if (is_mem64) {
                if (sbits < 64u) emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
            } else {
                if (sbits == 64u) emit_op(fc, WASM_OP_I32_WRAP_I64);
            }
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
                    emit_ptr_const(fc, (uint64_t)off);
                    emit_ptr_op(fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
                }
            } else {
                /* Dynamic alloca_ptr in non-entry block (keep $__stack_pointer 16-byte aligned) */
                uint64_t sz = inst->imm_u64 > 0u ? inst->imm_u64 : 1u;
                uint64_t al = inst->align > 0u ? (uint64_t)inst->align : 1u;
                if (al < 16u) al = 16u;
                emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
                emit_ptr_const(fc, sz);
                emit_ptr_op(fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
                emit_ptr_const(fc, ~(al - 1u));
                emit_ptr_op(fc, WASM_OP_I32_AND, WASM_OP_I64_AND);
                uint32_t tmp = wf_tmp_ptr(fc, 0u);
                emit_u32(fc, WASM_OP_LOCAL_TEE, tmp);
                emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
                emit_u32(fc, WASM_OP_LOCAL_GET, tmp);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

        case PIR_OP_ALLOCA_DYN: {
            bool is_mem64 = fc->lm->is_mem64;
            uint64_t al  = inst->align > 0u ? (uint64_t)inst->align : 16u;
            if (al < 16u) al = 16u;
            uint32_t tmp = wf_tmp_ptr(fc, 0u);
            PirType sz_ty = operand_type(fc, &inst->operands[0]);
            if (sz_ty.kind == PIR_TYPE_SCALAR && sz_ty.u.scalar == PIR_SCALAR_VOID) {
                sz_ty = pir_type_scalar(is_mem64 ? PIR_SCALAR_I64 : PIR_SCALAR_I32);
            }
            unsigned sbits = pir_int_bits(sz_ty, is_mem64);
            emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
            emit_operand(fc, &inst->operands[0], sz_ty);
            if (is_mem64) {
                if (sbits < 64u) emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
            } else {
                if (sbits == 64u) emit_op(fc, WASM_OP_I32_WRAP_I64);
            }
            emit_ptr_op(fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_ptr_const(fc, ~(al - 1u));
            emit_ptr_op(fc, WASM_OP_I32_AND, WASM_OP_I64_AND);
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

        case PIR_OP_PTR_ADD: {
            bool is_mem64 = fc->lm->is_mem64;
            PirType off_ty = operand_type(fc, &inst->operands[1]);
            if (off_ty.kind == PIR_TYPE_SCALAR && off_ty.u.scalar == PIR_SCALAR_VOID) {
                off_ty = pir_type_scalar(is_mem64 ? PIR_SCALAR_I64 : PIR_SCALAR_I32);
            }
            unsigned obits = pir_int_bits(off_ty, is_mem64);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_operand(fc, &inst->operands[1], off_ty);
            if (is_mem64) {
                if (obits < 32u) {
                    emit_sext_subword_i32(fc, obits);
                    emit_op(fc, WASM_OP_I64_EXTEND_I32_S);
                } else if (obits == 32u) {
                    emit_op(fc, WASM_OP_I64_EXTEND_I32_S);
                }
                emit_op(fc, WASM_OP_I64_ADD);
            } else {
                if (obits < 32u) {
                    emit_sext_subword_i32(fc, obits);
                } else if (obits == 64u) {
                    emit_op(fc, WASM_OP_I32_WRAP_I64);
                }
                emit_op(fc, WASM_OP_I32_ADD);
            }
            emit_store_result(fc, inst->results[0]);
            return true;
        }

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
            unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
            /* Keep ptr_loc (slot 0) and old_loc (slot 1) disjoint even when both are i64 on wasm64! */
            uint32_t ptr_loc = wf_tmp_ptr(fc, 0u);
            emit_operand(fc, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_u32(fc, WASM_OP_LOCAL_TEE, ptr_loc);
            emit_load_typed(fc, inst->ty, bits / 8u, 0u);
            uint32_t old_loc = (bits == 64u) ? wf_tmp_i64(fc, 1u) : wf_tmp_i32(fc, 1u);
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
            unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
            /* Keep ptr_loc (slot 0), ok_loc (i32 slot 1), and old_loc disjoint on both wasm32/wasm64 */
            uint32_t ptr_loc = wf_tmp_ptr(fc, 0u);
            uint32_t ok_loc  = wf_tmp_i32(fc, 1u);
            uint32_t old_loc = (bits == 64u) ? wf_tmp_i64(fc, 1u) : wf_tmp_i32(fc, 2u);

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
                emit_ptr_const(fc, 0u);
            }
            emit_ptr_store(fc, ptr_bytes_of(fc->lm->is_mem64), 0u);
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
            unsigned bits = pir_int_bits(inst->ty, fc->lm->is_mem64);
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
                fc->lm->mem_cursor = pir_frame_align_up_u64(fc->lm->mem_cursor, 4u);
                uint64_t jt_addr = fc->lm->mem_cursor;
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
                fc->lm->mem_cursor += (uint64_t)span * 4u;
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
                if (fc->lm->is_mem64) {
                    emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
                    emit_i64_const(fc, 2u);
                    emit_op(fc, WASM_OP_I64_SHL);
                    emit_i64_const(fc, jt_addr);
                    emit_op(fc, WASM_OP_I64_ADD);
                } else {
                    emit_i32_const(fc, 2);
                    emit_op(fc, WASM_OP_I32_SHL);
                    emit_i32_const(fc, (int32_t)(uint32_t)jt_addr);
                    emit_op(fc, WASM_OP_I32_ADD);
                }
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
                           "%s: unlowered opcode %d reached backend",
                           wasm_arch_tag(fc->lm->is_mem64), (int)inst->op);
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
        if (!pir_type_to_wasm(fn->values.data[v].type, lm->is_mem64, &vt)) {
            pir_diag_error(lm->diag, fn->src_line, 0u,
                           "%s: unsupported SSA value type in function '@%s'",
                           wasm_arch_tag(lm->is_mem64), fn->name);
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
        WasmValType pvt = ptr_val_type(lm->is_mem64);
        fc.saved_sp_local = wf_alloc_local(&fc, pvt);
        if (fc.static_frame_size > 0u) {
            fc.fp_local = wf_alloc_local(&fc, pvt);
        }
    }
    bool need_dispatch = (fn->blocks.len > 1u) ||
                         (fn->blocks.len == 1u && block_branches_to_self(fn, 0u));
    if (need_dispatch) {
        fc.pc_local = wf_alloc_local(&fc, WASM_VAL_I32);
    }

    /* 4. Emit prologue: canonicalize i8/i16 params and allocate shadow-stack frame */
    for (uint32_t p = 0u; p < fn->param_count; ++p) {
        unsigned pbits = pir_int_bits(fn->params[p].type, lm->is_mem64);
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
            emit_ptr_const(&fc, (uint64_t)fc.static_frame_size);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            if (max_static_align > 16u) {
                emit_ptr_const(&fc, ~((uint64_t)max_static_align - 1u));
                emit_ptr_op(&fc, WASM_OP_I32_AND, WASM_OP_I64_AND);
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
 * WASI Preview 1 Built-In Shim Synthesis (Zero "env" Imports for Stdlib/PAL)
 * ========================================================================= */

static int match_wasi_import_name(const char *name) {
    for (int i = 0; i < (int)WASI_IMP_COUNT; ++i) {
        if (strcmp(name, WASI_IMPORTS[i].name) == 0) return i;
    }
    return -1;
}

static bool type_matches_wasi_import(const WasmTypeSig *t, WasiImportKind k) {
    const WasiImportDesc *d = &WASI_IMPORTS[k];
    if (t->param_count != d->param_count || t->has_result != d->has_result) return false;
    if (d->has_result && t->result != d->result) return false;
    for (uint32_t i = 0u; i < d->param_count; ++i) {
        if (t->params[i] != d->params[i]) return false;
    }
    return true;
}

static bool is_wasm_int_type(WasmValType vt) {
    return vt == WASM_VAL_I32 || vt == WASM_VAL_I64;
}

static bool sig_all_int_types(const WasmTypeSig *t) {
    if (t->has_result && !is_wasm_int_type(t->result)) return false;
    for (uint32_t i = 0u; i < t->param_count; ++i) {
        if (!is_wasm_int_type(t->params[i])) return false;
    }
    return true;
}

static WasiShimKind classify_wasi_shim(const char *name, const WasmTypeSig *t) {
    if (!sig_all_int_types(t)) return WASI_SHIM_NONE;
    if (strcmp(name, "putchar") == 0 || strcmp(name, "__pir_putc") == 0) {
        return (t->param_count == 1u) ? WASI_SHIM_PUTCHAR : WASI_SHIM_NONE;
    }
    if (strcmp(name, "puts") == 0) {
        return (t->param_count == 1u) ? WASI_SHIM_PUTS : WASI_SHIM_NONE;
    }
    if (strcmp(name, "write") == 0 || strcmp(name, "__pir_os_fd_write") == 0) {
        return (t->param_count == 3u) ? WASI_SHIM_WRITE : WASI_SHIM_NONE;
    }
    if (strcmp(name, "__pir_puti64") == 0) {
        return (t->param_count == 1u) ? WASI_SHIM_PUTI64 : WASI_SHIM_NONE;
    }
    if (strcmp(name, "exit") == 0 || strcmp(name, "_exit") == 0 ||
        strcmp(name, "__pir_os_exit") == 0) {
        return (t->param_count == 1u && !t->has_result) ? WASI_SHIM_EXIT : WASI_SHIM_NONE;
    }
    if (strcmp(name, "abort") == 0 || strcmp(name, "__pir_os_abort") == 0) {
        return (t->param_count == 0u && !t->has_result) ? WASI_SHIM_ABORT : WASI_SHIM_NONE;
    }
    if (strcmp(name, "malloc") == 0 || strcmp(name, "__pir_os_alloc") == 0) {
        return (t->param_count == 1u && t->has_result) ? WASI_SHIM_MALLOC : WASI_SHIM_NONE;
    }
    if (strcmp(name, "calloc") == 0 || strcmp(name, "__pir_os_calloc") == 0) {
        return (t->param_count == 2u && t->has_result) ? WASI_SHIM_CALLOC : WASI_SHIM_NONE;
    }
    if (strcmp(name, "realloc") == 0 || strcmp(name, "__pir_os_realloc") == 0) {
        return (t->param_count == 2u && t->has_result) ? WASI_SHIM_REALLOC : WASI_SHIM_NONE;
    }
    if (strcmp(name, "free") == 0 || strcmp(name, "__pir_os_free") == 0) {
        return (t->param_count == 1u && !t->has_result) ? WASI_SHIM_FREE : WASI_SHIM_NONE;
    }
    if (strcmp(name, "memcpy") == 0 || strcmp(name, "memmove") == 0) {
        return (t->param_count == 3u) ? WASI_SHIM_MEMCPY : WASI_SHIM_NONE;
    }
    if (strcmp(name, "memset") == 0) {
        return (t->param_count == 3u) ? WASI_SHIM_MEMSET : WASI_SHIM_NONE;
    }
    if (strcmp(name, "memcmp") == 0) {
        return (t->param_count == 3u && t->has_result) ? WASI_SHIM_MEMCMP : WASI_SHIM_NONE;
    }
    if (strcmp(name, "strlen") == 0) {
        return (t->param_count == 1u && t->has_result) ? WASI_SHIM_STRLEN : WASI_SHIM_NONE;
    }
    if (strcmp(name, "strcmp") == 0) {
        return (t->param_count == 2u && t->has_result) ? WASI_SHIM_STRCMP : WASI_SHIM_NONE;
    }
    if (strcmp(name, "strncmp") == 0) {
        return (t->param_count == 3u && t->has_result) ? WASI_SHIM_STRNCMP : WASI_SHIM_NONE;
    }
    if (strcmp(name, "strcpy") == 0) {
        return (t->param_count == 2u) ? WASI_SHIM_STRCPY : WASI_SHIM_NONE;
    }
    if (strcmp(name, "__pir_os_clock_mono_ns") == 0) {
        return (t->param_count == 0u && t->has_result && t->result == WASM_VAL_I64)
               ? WASI_SHIM_CLOCK_MONO_NS : WASI_SHIM_NONE;
    }
    if (strcmp(name, "__pir_os_clock_wall_ns") == 0) {
        return (t->param_count == 0u && t->has_result && t->result == WASM_VAL_I64)
               ? WASI_SHIM_CLOCK_WALL_NS : WASI_SHIM_NONE;
    }
    return WASI_SHIM_NONE;
}

static void shim_init_ctx(WasmFuncCtx *fc, WasmLowerMod *lm, WasmFuncDef *wf, uint32_t nparams) {
    memset(fc, 0, sizeof(*fc));
    fc->lm                = lm;
    fc->wf                = wf;
    fc->param_local_count = nparams;
    fc->fp_local          = UINT32_MAX;
    fc->saved_sp_local    = UINT32_MAX;
    fc->pc_local          = UINT32_MAX;
    fc->vararg_local      = UINT32_MAX;
    for (uint32_t i = 0u; i < 4u; ++i) { fc->tmp_i32[i] = UINT32_MAX; fc->tmp_i64[i] = UINT32_MAX; }
    for (uint32_t i = 0u; i < 2u; ++i) { fc->tmp_f32[i] = UINT32_MAX; fc->tmp_f64[i] = UINT32_MAX; }
}

static void shim_to_ptr(WasmFuncCtx *fc, WasmValType from) {
    if (fc->lm->is_mem64) {
        if (from == WASM_VAL_I32) emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
    } else {
        if (from == WASM_VAL_I64) emit_op(fc, WASM_OP_I32_WRAP_I64);
    }
}

static void shim_from_ptr(WasmFuncCtx *fc, WasmValType to) {
    if (fc->lm->is_mem64) {
        if (to == WASM_VAL_I32) emit_op(fc, WASM_OP_I32_WRAP_I64);
    } else {
        if (to == WASM_VAL_I64) emit_op(fc, WASM_OP_I64_EXTEND_I32_U);
    }
}

static void shim_ptr_to_i32(WasmFuncCtx *fc) {
    if (fc->lm->is_mem64) emit_op(fc, WASM_OP_I32_WRAP_I64);
}

static void shim_to_i32(WasmFuncCtx *fc, WasmValType from) {
    if (from == WASM_VAL_I64) emit_op(fc, WASM_OP_I32_WRAP_I64);
}

static void shim_i32_to_res(WasmFuncCtx *fc, WasmValType to, bool is_signed) {
    if (to == WASM_VAL_I64) {
        emit_op(fc, is_signed ? WASM_OP_I64_EXTEND_I32_S : WASM_OP_I64_EXTEND_I32_U);
    }
}

static void shim_sp_alloc(WasmFuncCtx *fc, uint32_t bytes, uint32_t sp_loc) {
    emit_u32(fc, WASM_OP_GLOBAL_GET, fc->lm->wm->sp_global_idx);
    emit_ptr_const(fc, (uint64_t)bytes);
    emit_ptr_op(fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
    emit_u32(fc, WASM_OP_LOCAL_TEE, sp_loc);
    emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
}

static void shim_sp_free(WasmFuncCtx *fc, uint32_t bytes, uint32_t sp_loc) {
    emit_u32(fc, WASM_OP_LOCAL_GET, sp_loc);
    emit_ptr_const(fc, (uint64_t)bytes);
    emit_ptr_op(fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
    emit_u32(fc, WASM_OP_GLOBAL_SET, fc->lm->wm->sp_global_idx);
}

static void shim_emit_sp_off_i32(WasmFuncCtx *fc, uint32_t sp_loc, uint64_t off) {
    emit_u32(fc, WASM_OP_LOCAL_GET, sp_loc);
    if (off != 0u) {
        emit_ptr_const(fc, off);
        emit_ptr_op(fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
    }
    shim_ptr_to_i32(fc);
}

/* Call WASI fd_write(fd_on_stack, sp, iov_cnt, sp + nwritten_off) -> i32 errno. */
static void shim_emit_fd_write(WasmFuncCtx *fc, uint32_t sp_loc, int32_t iov_cnt,
                               uint64_t nwritten_off) {
    shim_emit_sp_off_i32(fc, sp_loc, 0u);
    emit_i32_const(fc, iov_cnt);
    shim_emit_sp_off_i32(fc, sp_loc, nwritten_off);
    emit_u32(fc, WASM_OP_CALL, fc->lm->wasi_imp_func_idx[WASI_IMP_FD_WRITE]);
}

/* Internal bump allocator: $__wasi_alloc(req: ptr) -> ptr.
 * Layout: [base + 0 .. base + 7]: i64 req_size; returns base + 16 (16-byte aligned). */
static void emit_wasi_alloc_body(WasmLowerMod *lm, WasmFuncDef *wf) {
    WasmFuncCtx fc;
    shim_init_ctx(&fc, lm, wf, 1u);
    WasmValType pvt = ptr_val_type(lm->is_mem64);
    uint32_t req = 0u;
    uint32_t total      = wf_alloc_local(&fc, pvt);
    uint32_t base       = wf_alloc_local(&fc, pvt);
    uint32_t end_p      = wf_alloc_local(&fc, pvt);
    uint32_t cur_bytes  = wf_alloc_local(&fc, pvt);
    uint32_t need_pages = wf_alloc_local(&fc, pvt);

    /* if (req == 0) req = 1; */
    emit_u32(&fc, WASM_OP_LOCAL_GET, req);
    emit_ptr_op(&fc, WASM_OP_I32_EQZ, WASM_OP_I64_EQZ);
    emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
    emit_ptr_const(&fc, 1u);
    emit_u32(&fc, WASM_OP_LOCAL_SET, req);
    emit_op(&fc, WASM_OP_END);

    /* total = (req + 31) & ~15 */
    emit_u32(&fc, WASM_OP_LOCAL_GET, req);
    emit_ptr_const(&fc, 31u);
    emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
    emit_ptr_const(&fc, ~UINT64_C(15));
    emit_ptr_op(&fc, WASM_OP_I32_AND, WASM_OP_I64_AND);
    emit_u32(&fc, WASM_OP_LOCAL_TEE, total);
    /* if (total <u req) return 0 */
    emit_u32(&fc, WASM_OP_LOCAL_GET, req);
    emit_ptr_op(&fc, WASM_OP_I32_LT_U, WASM_OP_I64_LT_U);
    emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
    emit_ptr_const(&fc, 0u);
    emit_op(&fc, WASM_OP_RETURN);
    emit_op(&fc, WASM_OP_END);

    /* base = $__heap_ptr; end_p = base + total; if (end_p <u base) return 0 */
    emit_u32(&fc, WASM_OP_GLOBAL_GET, lm->wm->heap_global_idx);
    emit_u32(&fc, WASM_OP_LOCAL_TEE, base);
    emit_u32(&fc, WASM_OP_LOCAL_GET, total);
    emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
    emit_u32(&fc, WASM_OP_LOCAL_TEE, end_p);
    emit_u32(&fc, WASM_OP_LOCAL_GET, base);
    emit_ptr_op(&fc, WASM_OP_I32_LT_U, WASM_OP_I64_LT_U);
    emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
    emit_ptr_const(&fc, 0u);
    emit_op(&fc, WASM_OP_RETURN);
    emit_op(&fc, WASM_OP_END);

    /* cur_bytes = memory.size << 16 */
    emit_op(&fc, WASM_OP_MEMORY_SIZE);
    emit_ptr_const(&fc, 16u);
    emit_ptr_op(&fc, WASM_OP_I32_SHL, WASM_OP_I64_SHL);
    emit_u32(&fc, WASM_OP_LOCAL_SET, cur_bytes);

    /* if (end_p >u cur_bytes) grow */
    emit_u32(&fc, WASM_OP_LOCAL_GET, end_p);
    emit_u32(&fc, WASM_OP_LOCAL_GET, cur_bytes);
    emit_ptr_op(&fc, WASM_OP_I32_GT_U, WASM_OP_I64_GT_U);
    emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
    emit_u32(&fc, WASM_OP_LOCAL_GET, end_p);
    emit_u32(&fc, WASM_OP_LOCAL_GET, cur_bytes);
    emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
    emit_ptr_const(&fc, 65535u);
    emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
    emit_ptr_const(&fc, 16u);
    emit_ptr_op(&fc, WASM_OP_I32_SHR_U, WASM_OP_I64_SHR_U);
    emit_u32(&fc, WASM_OP_LOCAL_TEE, need_pages);
    emit_op(&fc, WASM_OP_MEMORY_GROW);
    emit_ptr_const(&fc, UINT64_MAX);
    emit_ptr_op(&fc, WASM_OP_I32_EQ, WASM_OP_I64_EQ);
    emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
    emit_ptr_const(&fc, 0u);
    emit_op(&fc, WASM_OP_RETURN);
    emit_op(&fc, WASM_OP_END);
    emit_op(&fc, WASM_OP_END);

    /* Store i64 req size at base + 0, advance $__heap_ptr, return base + 16 */
    emit_u32(&fc, WASM_OP_LOCAL_GET, base);
    emit_u32(&fc, WASM_OP_LOCAL_GET, req);
    if (!lm->is_mem64) emit_op(&fc, WASM_OP_I64_EXTEND_I32_U);
    emit_mem(&fc, WASM_OP_I64_STORE, 8u, 8u, 0u);

    emit_u32(&fc, WASM_OP_LOCAL_GET, end_p);
    emit_u32(&fc, WASM_OP_GLOBAL_SET, lm->wm->heap_global_idx);

    emit_u32(&fc, WASM_OP_LOCAL_GET, base);
    emit_ptr_const(&fc, 16u);
    emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
}

static void emit_wasi_shim_body(WasmLowerMod *lm, uint32_t fi, WasmFuncDef *wf) {
    const WasmTypeSig *t = &lm->wm->types[wf->type_idx];
    WasiShimKind kind = (WasiShimKind)lm->func_wasi_shim[fi];
    WasmValType pvt = ptr_val_type(lm->is_mem64);
    WasmFuncCtx fc;
    shim_init_ctx(&fc, lm, wf, t->param_count);

    switch (kind) {
        case WASI_SHIM_NONE:
            emit_op(&fc, WASM_OP_UNREACHABLE);
            return;

        case WASI_SHIM_WRAP_WASI_IMP: {
            WasiImportKind ik = (WasiImportKind)lm->func_wasi_imp[fi];
            const WasiImportDesc *d = &WASI_IMPORTS[ik];
            for (uint32_t k = 0u; k < d->param_count; ++k) {
                if (k < t->param_count) {
                    emit_u32(&fc, WASM_OP_LOCAL_GET, k);
                    if (t->params[k] == WASM_VAL_I64 && d->params[k] == WASM_VAL_I32) {
                        emit_op(&fc, WASM_OP_I32_WRAP_I64);
                    } else if (t->params[k] == WASM_VAL_I32 && d->params[k] == WASM_VAL_I64) {
                        emit_op(&fc, WASM_OP_I64_EXTEND_I32_U);
                    }
                } else {
                    if (d->params[k] == WASM_VAL_I64) emit_i64_const(&fc, 0u);
                    else                              emit_i32_const(&fc, 0);
                }
            }
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_imp_func_idx[ik]);
            if (d->has_result && !t->has_result) {
                emit_op(&fc, WASM_OP_DROP);
            } else if (!d->has_result && t->has_result) {
                if (ik == WASI_IMP_PROC_EXIT) {
                    emit_op(&fc, WASM_OP_UNREACHABLE);
                } else {
                    switch (t->result) {
                        case WASM_VAL_I32: emit_i32_const(&fc, 0);  break;
                        case WASM_VAL_I64: emit_i64_const(&fc, 0u); break;
                        case WASM_VAL_F32: emit_f32_const(&fc, 0u); break;
                        case WASM_VAL_F64: emit_f64_const(&fc, 0u); break;
                    }
                }
            } else if (d->has_result && t->has_result) {
                if (d->result == WASM_VAL_I32 && t->result == WASM_VAL_I64) {
                    emit_op(&fc, WASM_OP_I64_EXTEND_I32_S);
                } else if (d->result == WASM_VAL_I64 && t->result == WASM_VAL_I32) {
                    emit_op(&fc, WASM_OP_I32_WRAP_I64);
                }
            }
            return;
        }

        case WASI_SHIM_PUTCHAR: {
            uint32_t sp  = wf_alloc_local(&fc, pvt);
            uint32_t err = wf_alloc_local(&fc, WASM_VAL_I32);
            shim_sp_alloc(&fc, 16u, sp);
            /* sp+12 = (u8)c */
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_i32(&fc, t->params[0]);
            emit_mem(&fc, WASM_OP_I32_STORE8, 1u, 1u, 12u);
            /* iov.buf = sp+12, iov.len = 1 */
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            shim_emit_sp_off_i32(&fc, sp, 12u);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_i32_const(&fc, 1);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 4u);
            /* fd_write(1, sp, 1, sp+8) */
            emit_i32_const(&fc, 1);
            shim_emit_fd_write(&fc, sp, 1, 8u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, err);
            shim_sp_free(&fc, 16u, sp);
            if (t->has_result) {
                emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
                shim_to_i32(&fc, t->params[0]);
                emit_i32_const(&fc, 0xFF);
                emit_op(&fc, WASM_OP_I32_AND);
                emit_i32_const(&fc, -1);
                emit_u32(&fc, WASM_OP_LOCAL_GET, err);
                emit_op(&fc, WASM_OP_I32_EQZ);
                emit_op(&fc, WASM_OP_SELECT);
                shim_i32_to_res(&fc, t->result, true);
            }
            return;
        }

        case WASI_SHIM_PUTS: {
            uint32_t s_ptr = wf_alloc_local(&fc, pvt);
            uint32_t sp    = wf_alloc_local(&fc, pvt);
            uint32_t cur   = wf_alloc_local(&fc, pvt);
            uint32_t len   = wf_alloc_local(&fc, pvt);
            uint32_t err   = wf_alloc_local(&fc, WASM_VAL_I32);
            /* Compute strlen(s) */
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, s_ptr);
            emit_u32(&fc, WASM_OP_LOCAL_SET, cur);
            emit_block_start(&fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cur);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_op(&fc, WASM_OP_I32_EQZ);
            emit_u32(&fc, WASM_OP_BR_IF, 1u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cur);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, cur);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cur);
            emit_u32(&fc, WASM_OP_LOCAL_GET, s_ptr);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_u32(&fc, WASM_OP_LOCAL_SET, len);

            /* 2 iovecs + nwritten + '\n' in 32-byte scratch frame */
            shim_sp_alloc(&fc, 32u, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, s_ptr);
            shim_ptr_to_i32(&fc);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, len);
            shim_ptr_to_i32(&fc);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 4u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_i32_const(&fc, 10);
            emit_mem(&fc, WASM_OP_I32_STORE8, 1u, 1u, 24u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            shim_emit_sp_off_i32(&fc, sp, 24u);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 8u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_i32_const(&fc, 1);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 12u);

            emit_i32_const(&fc, 1);
            shim_emit_fd_write(&fc, sp, 2, 16u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, err);
            shim_sp_free(&fc, 32u, sp);
            if (t->has_result) {
                emit_u32(&fc, WASM_OP_LOCAL_GET, len);
                shim_ptr_to_i32(&fc);
                emit_i32_const(&fc, 1);
                emit_op(&fc, WASM_OP_I32_ADD);
                emit_i32_const(&fc, -1);
                emit_u32(&fc, WASM_OP_LOCAL_GET, err);
                emit_op(&fc, WASM_OP_I32_EQZ);
                emit_op(&fc, WASM_OP_SELECT);
                shim_i32_to_res(&fc, t->result, true);
            }
            return;
        }

        case WASI_SHIM_WRITE: {
            uint32_t sp  = wf_alloc_local(&fc, pvt);
            uint32_t err = wf_alloc_local(&fc, WASM_VAL_I32);
            uint32_t nw  = wf_alloc_local(&fc, WASM_VAL_I32);
            /* Handle len <= 0 */
            emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
            if (t->params[2] == WASM_VAL_I64) {
                emit_i64_const(&fc, 0u);
                emit_op(&fc, WASM_OP_I64_LE_S);
            } else {
                emit_i32_const(&fc, 0);
                emit_op(&fc, WASM_OP_I32_LE_S);
            }
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            if (t->has_result) {
                emit_i32_const(&fc, 0);
                emit_i32_const(&fc, -1);
                emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
                if (t->params[2] == WASM_VAL_I64) emit_op(&fc, WASM_OP_I64_EQZ);
                else                              emit_op(&fc, WASM_OP_I32_EQZ);
                emit_op(&fc, WASM_OP_SELECT);
                shim_i32_to_res(&fc, t->result, true);
            }
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);

            shim_sp_alloc(&fc, 16u, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            shim_ptr_to_i32(&fc);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
            shim_to_i32(&fc, t->params[2]);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 4u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_i32_const(&fc, 0);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 8u);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_i32(&fc, t->params[0]);
            shim_emit_fd_write(&fc, sp, 1, 8u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, err);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_mem(&fc, WASM_OP_I32_LOAD, 4u, 4u, 8u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, nw);
            shim_sp_free(&fc, 16u, sp);

            if (t->has_result) {
                if (t->result == WASM_VAL_I64) {
                    emit_u32(&fc, WASM_OP_LOCAL_GET, nw);
                    emit_op(&fc, WASM_OP_I64_EXTEND_I32_U);
                    emit_i64_const(&fc, UINT64_MAX);
                    emit_u32(&fc, WASM_OP_LOCAL_GET, err);
                    emit_op(&fc, WASM_OP_I32_EQZ);
                    emit_op(&fc, WASM_OP_SELECT);
                } else {
                    emit_u32(&fc, WASM_OP_LOCAL_GET, nw);
                    emit_i32_const(&fc, -1);
                    emit_u32(&fc, WASM_OP_LOCAL_GET, err);
                    emit_op(&fc, WASM_OP_I32_EQZ);
                    emit_op(&fc, WASM_OP_SELECT);
                }
            }
            return;
        }

        case WASI_SHIM_PUTI64: {
            uint32_t sp     = wf_alloc_local(&fc, pvt);
            uint32_t pos    = wf_alloc_local(&fc, pvt);
            uint32_t len    = wf_alloc_local(&fc, pvt);
            uint32_t u      = wf_alloc_local(&fc, WASM_VAL_I64);
            uint32_t is_neg = wf_alloc_local(&fc, WASM_VAL_I32);

            shim_sp_alloc(&fc, 48u, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            if (t->params[0] == WASM_VAL_I32) emit_op(&fc, WASM_OP_I64_EXTEND_I32_S);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, u);
            emit_i64_const(&fc, 0u);
            emit_op(&fc, WASM_OP_I64_LT_S);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, is_neg);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_i64_const(&fc, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, u);
            emit_op(&fc, WASM_OP_I64_SUB);
            emit_u32(&fc, WASM_OP_LOCAL_SET, u);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_ptr_const(&fc, 48u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pos);

            emit_block_start(&fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pos);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, pos);
            emit_u32(&fc, WASM_OP_LOCAL_GET, u);
            emit_i64_const(&fc, 10u);
            emit_op(&fc, WASM_OP_I64_REM_U);
            emit_op(&fc, WASM_OP_I32_WRAP_I64);
            emit_i32_const(&fc, 48);
            emit_op(&fc, WASM_OP_I32_ADD);
            emit_mem(&fc, WASM_OP_I32_STORE8, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, u);
            emit_i64_const(&fc, 10u);
            emit_op(&fc, WASM_OP_I64_DIV_U);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, u);
            emit_op(&fc, WASM_OP_I64_EQZ);
            emit_u32(&fc, WASM_OP_BR_IF, 1u);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, is_neg);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pos);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, pos);
            emit_i32_const(&fc, 45); /* '-' */
            emit_mem(&fc, WASM_OP_I32_STORE8, 1u, 1u, 0u);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_ptr_const(&fc, 48u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pos);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_u32(&fc, WASM_OP_LOCAL_SET, len);

            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pos);
            shim_ptr_to_i32(&fc);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, len);
            shim_ptr_to_i32(&fc);
            emit_mem(&fc, WASM_OP_I32_STORE, 4u, 4u, 4u);

            emit_i32_const(&fc, 1);
            shim_emit_fd_write(&fc, sp, 1, 8u);
            emit_op(&fc, WASM_OP_DROP);
            shim_sp_free(&fc, 48u, sp);

            if (t->has_result) {
                emit_u32(&fc, WASM_OP_LOCAL_GET, len);
                shim_from_ptr(&fc, t->result);
            }
            return;
        }

        case WASI_SHIM_EXIT:
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_i32(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_imp_func_idx[WASI_IMP_PROC_EXIT]);
            emit_op(&fc, WASM_OP_UNREACHABLE);
            return;

        case WASI_SHIM_ABORT:
            emit_i32_const(&fc, 134);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_imp_func_idx[WASI_IMP_PROC_EXIT]);
            emit_op(&fc, WASM_OP_UNREACHABLE);
            return;

        case WASI_SHIM_MALLOC:
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_alloc_func_idx);
            shim_from_ptr(&fc, t->result);
            return;

        case WASI_SHIM_CALLOC: {
            uint32_t n     = wf_alloc_local(&fc, pvt);
            uint32_t sz    = wf_alloc_local(&fc, pvt);
            uint32_t total = wf_alloc_local(&fc, pvt);
            uint32_t ptr   = wf_alloc_local(&fc, pvt);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, n);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, sz);

            /* Overflow check when n != 0 && sz != 0 */
            emit_u32(&fc, WASM_OP_LOCAL_GET, n);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sz);
            emit_ptr_op(&fc, WASM_OP_I32_MUL, WASM_OP_I64_MUL);
            emit_u32(&fc, WASM_OP_LOCAL_SET, total);

            emit_u32(&fc, WASM_OP_LOCAL_GET, n);
            emit_ptr_const(&fc, 0u);
            emit_ptr_op(&fc, WASM_OP_I32_NE, WASM_OP_I64_NE);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, total);
            emit_u32(&fc, WASM_OP_LOCAL_GET, n);
            emit_ptr_op(&fc, WASM_OP_I32_DIV_U, WASM_OP_I64_DIV_U);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sz);
            emit_ptr_op(&fc, WASM_OP_I32_NE, WASM_OP_I64_NE);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_ptr_const(&fc, 0u);
            shim_from_ptr(&fc, t->result);
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, total);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_alloc_func_idx);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, ptr);
            emit_ptr_const(&fc, 0u);
            emit_ptr_op(&fc, WASM_OP_I32_NE, WASM_OP_I64_NE);
            emit_u32(&fc, WASM_OP_LOCAL_GET, total);
            emit_ptr_const(&fc, 0u);
            emit_ptr_op(&fc, WASM_OP_I32_NE, WASM_OP_I64_NE);
            emit_op(&fc, WASM_OP_I32_AND);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, ptr);
            emit_i32_const(&fc, 0);
            emit_u32(&fc, WASM_OP_LOCAL_GET, total);
            emit_op(&fc, WASM_OP_MEMORY_FILL);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, ptr);
            shim_from_ptr(&fc, t->result);
            return;
        }

        case WASI_SHIM_REALLOC: {
            uint32_t old_p    = wf_alloc_local(&fc, pvt);
            uint32_t new_sz   = wf_alloc_local(&fc, pvt);
            uint32_t old_sz   = wf_alloc_local(&fc, pvt);
            uint32_t new_p    = wf_alloc_local(&fc, pvt);
            uint32_t copy_len = wf_alloc_local(&fc, pvt);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, old_p);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, new_sz);

            /* if (old_p == 0) return __wasi_alloc(new_sz) */
            emit_u32(&fc, WASM_OP_LOCAL_GET, old_p);
            emit_ptr_op(&fc, WASM_OP_I32_EQZ, WASM_OP_I64_EQZ);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, new_sz);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_alloc_func_idx);
            shim_from_ptr(&fc, t->result);
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);

            /* old_sz = *(i64*)(old_p - 16) */
            emit_u32(&fc, WASM_OP_LOCAL_GET, old_p);
            emit_ptr_const(&fc, 16u);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_mem(&fc, WASM_OP_I64_LOAD, 8u, 8u, 0u);
            if (!lm->is_mem64) emit_op(&fc, WASM_OP_I32_WRAP_I64);
            emit_u32(&fc, WASM_OP_LOCAL_SET, old_sz);

            emit_u32(&fc, WASM_OP_LOCAL_GET, new_sz);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_alloc_func_idx);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, new_p);
            emit_ptr_op(&fc, WASM_OP_I32_EQZ, WASM_OP_I64_EQZ);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_ptr_const(&fc, 0u);
            shim_from_ptr(&fc, t->result);
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);

            /* copy_len = min(old_sz, new_sz) */
            emit_u32(&fc, WASM_OP_LOCAL_GET, old_sz);
            emit_u32(&fc, WASM_OP_LOCAL_GET, new_sz);
            emit_u32(&fc, WASM_OP_LOCAL_GET, old_sz);
            emit_u32(&fc, WASM_OP_LOCAL_GET, new_sz);
            emit_ptr_op(&fc, WASM_OP_I32_LT_U, WASM_OP_I64_LT_U);
            emit_op(&fc, WASM_OP_SELECT);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, copy_len);
            emit_ptr_const(&fc, 0u);
            emit_ptr_op(&fc, WASM_OP_I32_NE, WASM_OP_I64_NE);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, new_p);
            emit_u32(&fc, WASM_OP_LOCAL_GET, old_p);
            emit_u32(&fc, WASM_OP_LOCAL_GET, copy_len);
            emit_op(&fc, WASM_OP_MEMORY_COPY);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, new_p);
            shim_from_ptr(&fc, t->result);
            return;
        }

        case WASI_SHIM_FREE:
            /* Bump allocator free is a safe no-op */
            return;

        case WASI_SHIM_MEMCPY:
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
            shim_to_ptr(&fc, t->params[2]);
            emit_op(&fc, WASM_OP_MEMORY_COPY);
            if (t->has_result) {
                emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
                shim_to_ptr(&fc, t->params[0]);
                shim_from_ptr(&fc, t->result);
            }
            return;

        case WASI_SHIM_MEMSET:
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_i32(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
            shim_to_ptr(&fc, t->params[2]);
            emit_op(&fc, WASM_OP_MEMORY_FILL);
            if (t->has_result) {
                emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
                shim_to_ptr(&fc, t->params[0]);
                shim_from_ptr(&fc, t->result);
            }
            return;

        case WASI_SHIM_MEMCMP: {
            uint32_t pa = wf_alloc_local(&fc, pvt);
            uint32_t pb = wf_alloc_local(&fc, pvt);
            uint32_t i  = wf_alloc_local(&fc, pvt);
            uint32_t n  = wf_alloc_local(&fc, pvt);
            uint32_t ca = wf_alloc_local(&fc, WASM_VAL_I32);
            uint32_t cb = wf_alloc_local(&fc, WASM_VAL_I32);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pa);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pb);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
            shim_to_ptr(&fc, t->params[2]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, n);

            emit_block_start(&fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, i);
            emit_u32(&fc, WASM_OP_LOCAL_GET, n);
            emit_ptr_op(&fc, WASM_OP_I32_GE_U, WASM_OP_I64_GE_U);
            emit_u32(&fc, WASM_OP_BR_IF, 1u);

            emit_u32(&fc, WASM_OP_LOCAL_GET, pa);
            emit_u32(&fc, WASM_OP_LOCAL_GET, i);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, ca);

            emit_u32(&fc, WASM_OP_LOCAL_GET, pb);
            emit_u32(&fc, WASM_OP_LOCAL_GET, i);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, cb);

            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cb);
            emit_op(&fc, WASM_OP_I32_NE);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cb);
            emit_op(&fc, WASM_OP_I32_SUB);
            shim_i32_to_res(&fc, t->result, true);
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, i);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, i);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);

            emit_i32_const(&fc, 0);
            shim_i32_to_res(&fc, t->result, true);
            return;
        }

        case WASI_SHIM_STRLEN: {
            uint32_t s_ptr = wf_alloc_local(&fc, pvt);
            uint32_t p     = wf_alloc_local(&fc, pvt);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, s_ptr);
            emit_u32(&fc, WASM_OP_LOCAL_SET, p);
            emit_block_start(&fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, p);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_op(&fc, WASM_OP_I32_EQZ);
            emit_u32(&fc, WASM_OP_BR_IF, 1u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, p);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, p);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);
            emit_u32(&fc, WASM_OP_LOCAL_GET, p);
            emit_u32(&fc, WASM_OP_LOCAL_GET, s_ptr);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            shim_from_ptr(&fc, t->result);
            return;
        }

        case WASI_SHIM_STRCMP: {
            uint32_t pa = wf_alloc_local(&fc, pvt);
            uint32_t pb = wf_alloc_local(&fc, pvt);
            uint32_t ca = wf_alloc_local(&fc, WASM_VAL_I32);
            uint32_t cb = wf_alloc_local(&fc, WASM_VAL_I32);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pa);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pb);

            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pa);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pb);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, cb);

            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cb);
            emit_op(&fc, WASM_OP_I32_NE);
            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_op(&fc, WASM_OP_I32_EQZ);
            emit_op(&fc, WASM_OP_I32_OR);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cb);
            emit_op(&fc, WASM_OP_I32_SUB);
            shim_i32_to_res(&fc, t->result, true);
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, pa);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pa);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pb);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pb);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);

            emit_i32_const(&fc, 0);
            shim_i32_to_res(&fc, t->result, true);
            return;
        }

        case WASI_SHIM_STRNCMP: {
            uint32_t pa  = wf_alloc_local(&fc, pvt);
            uint32_t pb  = wf_alloc_local(&fc, pvt);
            uint32_t rem = wf_alloc_local(&fc, pvt);
            uint32_t ca  = wf_alloc_local(&fc, WASM_VAL_I32);
            uint32_t cb  = wf_alloc_local(&fc, WASM_VAL_I32);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pa);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pb);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 2u);
            shim_to_ptr(&fc, t->params[2]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, rem);

            emit_block_start(&fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, rem);
            emit_ptr_op(&fc, WASM_OP_I32_EQZ, WASM_OP_I64_EQZ);
            emit_u32(&fc, WASM_OP_BR_IF, 1u);

            emit_u32(&fc, WASM_OP_LOCAL_GET, pa);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pb);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, cb);

            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cb);
            emit_op(&fc, WASM_OP_I32_NE);
            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_op(&fc, WASM_OP_I32_EQZ);
            emit_op(&fc, WASM_OP_I32_OR);
            emit_block_start(&fc, WASM_OP_IF, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, ca);
            emit_u32(&fc, WASM_OP_LOCAL_GET, cb);
            emit_op(&fc, WASM_OP_I32_SUB);
            shim_i32_to_res(&fc, t->result, true);
            emit_op(&fc, WASM_OP_RETURN);
            emit_op(&fc, WASM_OP_END);

            emit_u32(&fc, WASM_OP_LOCAL_GET, pa);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pa);
            emit_u32(&fc, WASM_OP_LOCAL_GET, pb);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, pb);
            emit_u32(&fc, WASM_OP_LOCAL_GET, rem);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_SUB, WASM_OP_I64_SUB);
            emit_u32(&fc, WASM_OP_LOCAL_SET, rem);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);

            emit_i32_const(&fc, 0);
            shim_i32_to_res(&fc, t->result, true);
            return;
        }

        case WASI_SHIM_STRCPY: {
            uint32_t d = wf_alloc_local(&fc, pvt);
            uint32_t s = wf_alloc_local(&fc, pvt);
            uint32_t c = wf_alloc_local(&fc, WASM_VAL_I32);

            emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
            shim_to_ptr(&fc, t->params[0]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, d);
            emit_u32(&fc, WASM_OP_LOCAL_GET, 1u);
            shim_to_ptr(&fc, t->params[1]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, s);

            emit_block_start(&fc, WASM_OP_BLOCK, WASM_BLOCK_VOID);
            emit_block_start(&fc, WASM_OP_LOOP, WASM_BLOCK_VOID);
            emit_u32(&fc, WASM_OP_LOCAL_GET, d);
            emit_u32(&fc, WASM_OP_LOCAL_GET, s);
            emit_mem(&fc, WASM_OP_I32_LOAD8_U, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_TEE, c);
            emit_mem(&fc, WASM_OP_I32_STORE8, 1u, 1u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, c);
            emit_op(&fc, WASM_OP_I32_EQZ);
            emit_u32(&fc, WASM_OP_BR_IF, 1u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, d);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, d);
            emit_u32(&fc, WASM_OP_LOCAL_GET, s);
            emit_ptr_const(&fc, 1u);
            emit_ptr_op(&fc, WASM_OP_I32_ADD, WASM_OP_I64_ADD);
            emit_u32(&fc, WASM_OP_LOCAL_SET, s);
            emit_u32(&fc, WASM_OP_BR, 0u);
            emit_op(&fc, WASM_OP_END);
            emit_op(&fc, WASM_OP_END);

            if (t->has_result) {
                emit_u32(&fc, WASM_OP_LOCAL_GET, 0u);
                shim_to_ptr(&fc, t->params[0]);
                shim_from_ptr(&fc, t->result);
            }
            return;
        }

        case WASI_SHIM_CLOCK_MONO_NS:
        case WASI_SHIM_CLOCK_WALL_NS: {
            uint32_t sp  = wf_alloc_local(&fc, pvt);
            uint32_t err = wf_alloc_local(&fc, WASM_VAL_I32);
            uint32_t ts  = wf_alloc_local(&fc, WASM_VAL_I64);
            int32_t cid  = (kind == WASI_SHIM_CLOCK_WALL_NS) ? 0 : 1;

            shim_sp_alloc(&fc, 16u, sp);
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_i64_const(&fc, 0u);
            emit_mem(&fc, WASM_OP_I64_STORE, 8u, 8u, 0u);

            emit_i32_const(&fc, cid);
            emit_i64_const(&fc, 1u); /* precision = 1ns */
            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            shim_ptr_to_i32(&fc);
            emit_u32(&fc, WASM_OP_CALL, lm->wasi_imp_func_idx[WASI_IMP_CLOCK_TIME_GET]);
            emit_u32(&fc, WASM_OP_LOCAL_SET, err);

            emit_u32(&fc, WASM_OP_LOCAL_GET, sp);
            emit_mem(&fc, WASM_OP_I64_LOAD, 8u, 8u, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_SET, ts);
            shim_sp_free(&fc, 16u, sp);

            emit_u32(&fc, WASM_OP_LOCAL_GET, ts);
            emit_i64_const(&fc, 0u);
            emit_u32(&fc, WASM_OP_LOCAL_GET, err);
            emit_op(&fc, WASM_OP_I32_EQZ);
            emit_op(&fc, WASM_OP_SELECT);
            return;
        }
    }
}

static void emit_wasi_start_body(WasmLowerMod *lm, WasmFuncDef *wf) {
    WasmFuncCtx fc;
    shim_init_ctx(&fc, lm, wf, 0u);
    const WasmTypeSig *mt = &lm->wm->types[lm->func_type_idx[lm->wasi_main_fi]];
    for (uint32_t k = 0u; k < mt->param_count; ++k) {
        switch (mt->params[k]) {
            case WASM_VAL_I32: emit_i32_const(&fc, 0); break;
            case WASM_VAL_I64: emit_i64_const(&fc, 0u); break;
            case WASM_VAL_F32: emit_f32_const(&fc, 0u); break;
            case WASM_VAL_F64: emit_f64_const(&fc, 0u); break;
        }
    }
    emit_u32(&fc, WASM_OP_CALL, lm->func_wasm_idx[lm->wasi_main_fi]);
    if (!mt->has_result) {
        emit_i32_const(&fc, 0);
    } else if (mt->result == WASM_VAL_I64) {
        emit_op(&fc, WASM_OP_I32_WRAP_I64);
    } else if (mt->result == WASM_VAL_F32 || mt->result == WASM_VAL_F64) {
        emit_op(&fc, WASM_OP_DROP);
        emit_i32_const(&fc, 0);
    }
    emit_u32(&fc, WASM_OP_CALL, lm->wasi_imp_func_idx[WASI_IMP_PROC_EXIT]);
}

static uint32_t wasm_push_import_func(WasmModule *wm, const char *mod_name,
                                      const char *field_name, uint32_t type_idx) {
    if (wm->import_count == wm->import_cap) {
        uint32_t ncap = wm->import_cap ? (wm->import_cap * 2u) : 16u;
        WasmImportFunc *nd = (WasmImportFunc *)realloc(wm->imports,
                                                       (size_t)ncap * sizeof(WasmImportFunc));
        if (!nd) abort();
        wm->imports    = nd;
        wm->import_cap = ncap;
    }
    uint32_t widx = wm->import_count++;
    WasmImportFunc *imp = &wm->imports[widx];
    imp->mod_name   = mod_name;
    imp->field_name = field_name;
    imp->type_idx   = type_idx;
    imp->func_idx   = widx;
    return widx;
}

static uint32_t wasm_push_func_def(WasmModule *wm, const char *name, uint32_t type_idx) {
    if (wm->func_count == wm->func_cap) {
        uint32_t ncap = wm->func_cap ? (wm->func_cap * 2u) : 16u;
        WasmFuncDef *nd = (WasmFuncDef *)realloc(wm->funcs,
                                                 (size_t)ncap * sizeof(WasmFuncDef));
        if (!nd) abort();
        wm->funcs    = nd;
        wm->func_cap = ncap;
    }
    uint32_t didx = wm->func_count++;
    WasmFuncDef *wf = &wm->funcs[didx];
    memset(wf, 0, sizeof(*wf));
    wf->name     = name;
    wf->type_idx = type_idx;
    wf->func_idx = wm->import_count + didx;
    return didx;
}

/* =========================================================================
 * Top-Level Module Lowering
 * ========================================================================= */

static void mark_sym_ref(WasmLowerMod *lm, const char *name, bool is_direct_call) {
    if (!name) return;
    uint32_t fi = find_func_id_by_name(lm, name);
    if (fi != PIR_INVALID_ID) {
        lm->func_used[fi] = true;
        if (!is_direct_call) lm->func_addr_taken[fi] = true;
        return;
    }
    uint32_t gi = find_global_id_by_name(lm, name);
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
                       "%s: cannot export unresolved extern global '@%s'",
                       wasm_arch_tag(lm->is_mem64), strip_raw_prefix(g->name));
        return false;
    }
    if (lm->global_wasm_idx[gi] == UINT32_MAX) {
        lm->global_wasm_idx[gi] = wasm_add_global_def(lm->wm, strip_raw_prefix(g->name),
                                                      ptr_val_type(lm->is_mem64), false,
                                                      (int64_t)lm->global_addr[gi]);
    }
    *out_gidx = lm->global_wasm_idx[gi];
    return true;
}

bool pir_wasm_lower_module(const PirModule *mod, const PirTargetSpec *target,
                           WasmModule *out_wm, PirDiag *diag) {
    memset(out_wm, 0, sizeof(*out_wm));
    out_wm->is_mem64        = (target->arch == PIR_ARCH_WASM64);
    out_wm->is_wasi         = (target->os == PIR_OS_WASI);
    out_wm->heap_global_idx = UINT32_MAX;

    WasmLowerMod lm;
    memset(&lm, 0, sizeof(lm));
    lm.mod                 = mod;
    lm.target              = target;
    lm.wm                  = out_wm;
    lm.diag                = diag;
    lm.is_mem64            = out_wm->is_mem64;
    lm.is_wasi             = out_wm->is_wasi;
    lm.mem_cursor          = 1024u; /* Reserve 0x0000..0x03FF as NULL guard */
    lm.wasi_alloc_func_idx = UINT32_MAX;
    lm.wasi_alloc_def_idx  = UINT32_MAX;
    lm.heap_def_idx        = UINT32_MAX;
    lm.wasi_main_fi        = PIR_INVALID_ID;
    lm.wasi_start_func_idx = UINT32_MAX;
    lm.wasi_start_def_idx  = UINT32_MAX;
    for (int k = 0; k < (int)WASI_IMP_COUNT; ++k) lm.wasi_imp_func_idx[k] = UINT32_MAX;

    lm.func_wasm_idx     = (uint32_t *)malloc((size_t)(mod->funcs.len + 1u) * sizeof(uint32_t));
    lm.func_type_idx     = (uint32_t *)malloc((size_t)(mod->funcs.len + 1u) * sizeof(uint32_t));
    lm.func_table_slot   = (uint32_t *)calloc((size_t)(mod->funcs.len + 1u), sizeof(uint32_t));
    lm.func_used         = (bool *)calloc((size_t)(mod->funcs.len + 1u), sizeof(bool));
    lm.func_addr_taken   = (bool *)calloc((size_t)(mod->funcs.len + 1u), sizeof(bool));
    lm.func_wasi_imp     = (int *)malloc((size_t)(mod->funcs.len + 1u) * sizeof(int));
    lm.func_wasi_shim    = (uint8_t *)calloc((size_t)(mod->funcs.len + 1u), sizeof(uint8_t));
    lm.func_shim_def_idx = (uint32_t *)malloc((size_t)(mod->funcs.len + 1u) * sizeof(uint32_t));
    lm.sig_type_idx      = (uint32_t *)malloc((size_t)(mod->sigs.len + 1u) * sizeof(uint32_t));
    lm.global_addr       = (uint64_t *)calloc((size_t)(mod->globals.len + 1u), sizeof(uint64_t));
    lm.global_used       = (bool *)calloc((size_t)(mod->globals.len + 1u), sizeof(bool));
    lm.global_import_idx = (uint32_t *)malloc((size_t)(mod->globals.len + 1u) * sizeof(uint32_t));
    lm.global_wasm_idx   = (uint32_t *)malloc((size_t)(mod->globals.len + 1u) * sizeof(uint32_t));
    if (!lm.func_wasm_idx || !lm.func_type_idx || !lm.func_table_slot ||
        !lm.func_used || !lm.func_addr_taken || !lm.func_wasi_imp ||
        !lm.func_wasi_shim || !lm.func_shim_def_idx || !lm.sig_type_idx ||
        !lm.global_addr || !lm.global_used || !lm.global_import_idx || !lm.global_wasm_idx) {
        abort();
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        lm.func_wasm_idx[i]     = UINT32_MAX;
        lm.func_type_idx[i]     = UINT32_MAX;
        lm.func_wasi_imp[i]     = -1;
        lm.func_shim_def_idx[i] = UINT32_MAX;
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        lm.global_import_idx[i] = UINT32_MAX;
        lm.global_wasm_idx[i]   = UINT32_MAX;
    }

    pir_symmap_init(&lm.alias_map, mod->aliases.len);
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        pir_symmap_put_if_absent(&lm.alias_map, mod->aliases.data[i].name, i);
    }
    pir_symmap_init(&lm.func_map, mod->funcs.len);
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        pir_symmap_put_if_absent(&lm.func_map, mod->funcs.data[i].name, i);
    }
    pir_symmap_init(&lm.global_map, mod->globals.len);
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        pir_symmap_put_if_absent(&lm.global_map, mod->globals.data[i].name, i);
    }
    pir_symmap_init(&lm.export_map, mod->funcs.len + mod->globals.len + mod->aliases.len + 4u);

    /* Phase 1: Scan references to mark used externs and address-taken functions */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (fn->naked_asm != NULL) {
            pir_diag_error(diag, fn->src_line, 0u,
                           "%s: naked assembly functions are not supported ('@%s')",
                           wasm_arch_tag(lm.is_mem64), fn->name);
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
        uint32_t gi = find_global_id_by_name(&lm, al->target);
        if (gi != PIR_INVALID_ID) {
            lm.global_used[gi] = true;
        }
        uint32_t fi = find_func_id_by_name(&lm, al->target);
        if (fi != PIR_INVALID_ID) {
            lm.func_used[fi] = true;
        }
    }

    /* Phase 2: Intern Wasm type signatures for all PirSigDefs and classify WASI shims */
    for (uint32_t si = 0u; si < mod->sigs.len; ++si) {
        const PirSigDef *sig = &mod->sigs.data[si];
        if (!intern_pir_sig(&lm, sig->params, sig->param_count, sig->is_variadic,
                            sig->ret_type, &lm.sig_type_idx[si], sig->src_line)) {
            goto fail;
        }
    }

    if (lm.is_wasi) {
        uint32_t main_fi  = find_func_id_by_name(&lm, "main");
        uint32_t start_fi = find_func_id_by_name(&lm, "_start");
        if (main_fi != PIR_INVALID_ID && mod->funcs.data[main_fi].is_defined &&
            (start_fi == PIR_INVALID_ID || !mod->funcs.data[start_fi].is_defined)) {
            lm.need_wasi_start = true;
            lm.wasi_main_fi    = main_fi;
            lm.wasi_imp_needed[WASI_IMP_PROC_EXIT] = true;
        }
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            const PirFunction *fn = &mod->funcs.data[fi];
            if (fn->is_defined || !lm.func_used[fi] || fn->is_weak_extern) continue;
            if (!intern_pir_sig(&lm, fn->params, fn->param_count, fn->is_variadic,
                                fn->ret_type, &lm.func_type_idx[fi], fn->src_line)) {
                goto fail;
            }
            const char *clean = strip_raw_prefix(fn->name);
            const WasmTypeSig *ts = &out_wm->types[lm.func_type_idx[fi]];
            int ik = match_wasi_import_name(clean);
            if (ik >= 0) {
                if (type_matches_wasi_import(ts, (WasiImportKind)ik)) {
                    lm.func_wasi_imp[fi] = ik;
                    lm.wasi_imp_needed[ik] = true;
                    continue;
                }
                if (sig_all_int_types(ts)) {
                    lm.func_wasi_imp[fi] = ik;
                    lm.wasi_imp_needed[ik] = true;
                    lm.func_wasi_shim[fi] = (uint8_t)WASI_SHIM_WRAP_WASI_IMP;
                    continue;
                }
                /* Incompatible float signature: fall back to regular "env" import. */
                continue;
            }
            if (!fn->is_variadic) {
                WasiShimKind sk = classify_wasi_shim(clean, ts);
                if (sk != WASI_SHIM_NONE) {
                    lm.func_wasi_shim[fi] = (uint8_t)sk;
                    if (sk == WASI_SHIM_PUTCHAR || sk == WASI_SHIM_PUTS ||
                        sk == WASI_SHIM_WRITE || sk == WASI_SHIM_PUTI64) {
                        lm.wasi_imp_needed[WASI_IMP_FD_WRITE] = true;
                    } else if (sk == WASI_SHIM_EXIT || sk == WASI_SHIM_ABORT) {
                        lm.wasi_imp_needed[WASI_IMP_PROC_EXIT] = true;
                    } else if (sk == WASI_SHIM_MALLOC || sk == WASI_SHIM_CALLOC ||
                               sk == WASI_SHIM_REALLOC) {
                        lm.need_wasi_alloc = true;
                    } else if (sk == WASI_SHIM_CLOCK_MONO_NS || sk == WASI_SHIM_CLOCK_WALL_NS) {
                        lm.wasi_imp_needed[WASI_IMP_CLOCK_TIME_GET] = true;
                    }
                }
            }
        }
    }

    /* Phase 3: Register ALL imported functions FIRST (Wasm index space requirement) */
    if (lm.is_wasi) {
        for (int k = 0; k < (int)WASI_IMP_COUNT; ++k) {
            if (!lm.wasi_imp_needed[k]) continue;
            const WasiImportDesc *d = &WASI_IMPORTS[k];
            uint32_t tidx = wasm_intern_type(out_wm, d->params, d->param_count,
                                             d->has_result, d->result);
            lm.wasi_imp_func_idx[k] = wasm_push_import_func(out_wm, "wasi_snapshot_preview1",
                                                            d->name, tidx);
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined || !lm.func_used[fi]) continue;
        if (fn->is_weak_extern) continue; /* Weak undef resolves to NULL (0) */
        if (lm.func_wasi_shim[fi] != (uint8_t)WASI_SHIM_NONE) {
            continue; /* Will be synthesized as a defined internal function in Phase 4 */
        }
        if (lm.func_wasi_imp[fi] >= 0) {
            lm.func_wasm_idx[fi] = lm.wasi_imp_func_idx[lm.func_wasi_imp[fi]];
            continue;
        }
        if (lm.func_type_idx[fi] == UINT32_MAX) {
            if (!intern_pir_sig(&lm, fn->params, fn->param_count, fn->is_variadic,
                                fn->ret_type, &lm.func_type_idx[fi], fn->src_line)) {
                goto fail;
            }
        }
        lm.func_wasm_idx[fi] = wasm_push_import_func(out_wm, "env",
                                                     strip_raw_prefix(fn->name),
                                                     lm.func_type_idx[fi]);
    }

    /* Phase 4: Register defined functions (user funcs, WASI shims, alloc helper, _start) */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (!intern_pir_sig(&lm, fn->params, fn->param_count, fn->is_variadic,
                            fn->ret_type, &lm.func_type_idx[fi], fn->src_line)) {
            goto fail;
        }
        uint32_t didx = wasm_push_func_def(out_wm, strip_raw_prefix(fn->name), lm.func_type_idx[fi]);
        lm.func_wasm_idx[fi] = out_wm->funcs[didx].func_idx;
    }
    if (lm.need_wasi_alloc) {
        WasmValType pvt = ptr_val_type(lm.is_mem64);
        uint32_t tidx = wasm_intern_type(out_wm, &pvt, 1u, true, pvt);
        lm.wasi_alloc_def_idx  = wasm_push_func_def(out_wm, "__wasi_alloc", tidx);
        lm.wasi_alloc_func_idx = out_wm->funcs[lm.wasi_alloc_def_idx].func_idx;
    }
    if (lm.is_wasi) {
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            if (lm.func_wasi_shim[fi] == (uint8_t)WASI_SHIM_NONE) continue;
            uint32_t didx = wasm_push_func_def(out_wm, strip_raw_prefix(mod->funcs.data[fi].name),
                                               lm.func_type_idx[fi]);
            lm.func_shim_def_idx[fi] = didx;
            lm.func_wasm_idx[fi]     = out_wm->funcs[didx].func_idx;
        }
    }
    if (lm.need_wasi_start) {
        uint32_t tidx = wasm_intern_type(out_wm, NULL, 0u, false, WASM_VAL_I32);
        lm.wasi_start_def_idx  = wasm_push_func_def(out_wm, "_start", tidx);
        lm.wasi_start_func_idx = out_wm->funcs[lm.wasi_start_def_idx].func_idx;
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
                uint32_t cfi = find_func_id_by_name(&lm, sym_operand_name(mod, &ins->operands[0]));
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

    /* Phase 6: Register imported extern globals, $__stack_pointer, $__heap_ptr, layout defined globals */
    WasmValType pvt = ptr_val_type(lm.is_mem64);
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
        ig->val_type   = pvt;
        ig->is_mutable = false;
        ig->global_idx = gidx;
        lm.global_import_idx[gi] = gidx;
    }
    /* Defined global 0 is always $__stack_pointer, right after imported globals. */
    out_wm->sp_global_idx = wasm_add_global_def(out_wm, "__stack_pointer", pvt, true, 0);
    if (lm.need_wasi_alloc) {
        lm.heap_def_idx = out_wm->global_count;
        out_wm->heap_global_idx = wasm_add_global_def(out_wm, "__heap_ptr", pvt, true, 0);
    }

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
        lm.mem_cursor      = pir_frame_align_up_u64(lm.mem_cursor, (uint64_t)al);
        lm.global_addr[gi] = lm.mem_cursor;
        lm.mem_cursor     += (uint64_t)sz;
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        if (g->linkage == PIR_LINK_EXTERN) continue;
        if (!serialize_global(&lm, g, lm.global_addr[gi])) goto fail;
    }

    /* Phase 7: Lower all defined function bodies + synthesize WASI helpers/shims/_start */
    {
        uint32_t didx = 0u;
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            if (!mod->funcs.data[fi].is_defined) continue;
            if (!lower_function(&lm, fi, &out_wm->funcs[didx])) goto fail;
            didx++;
        }
    }
    if (lm.need_wasi_alloc) {
        emit_wasi_alloc_body(&lm, &out_wm->funcs[lm.wasi_alloc_def_idx]);
    }
    if (lm.is_wasi) {
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            if (lm.func_wasi_shim[fi] == (uint8_t)WASI_SHIM_NONE) continue;
            emit_wasi_shim_body(&lm, fi, &out_wm->funcs[lm.func_shim_def_idx[fi]]);
        }
    }
    if (lm.need_wasi_start) {
        emit_wasi_start_body(&lm, &out_wm->funcs[lm.wasi_start_def_idx]);
    }

    /* Phase 8: Exports (memory, _start, exported/weak functions & data globals, exported aliases) */
    if (!wasm_add_export(&lm, "memory", WASM_EXPORT_MEMORY, 0u, 0u)) goto fail;
    if (lm.need_wasi_start) {
        if (!wasm_add_export(&lm, "_start", WASM_EXPORT_FUNC,
                             lm.wasi_start_func_idx, 0u)) {
            goto fail;
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (fn->linkage == PIR_LINK_EXPORT || fn->linkage == PIR_LINK_WEAK) {
            if (!wasm_add_export(&lm, fn->name, WASM_EXPORT_FUNC,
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
            if (!wasm_add_export(&lm, g->name, WASM_EXPORT_GLOBAL, gidx, g->src_line)) {
                goto fail;
            }
        }
    }
    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        const PirAlias *al = &mod->aliases.data[ai];
        if (al->linkage != PIR_LINK_EXPORT && al->linkage != PIR_LINK_WEAK) continue;
        uint32_t fi = find_func_id_by_name(&lm, al->target);
        if (fi != PIR_INVALID_ID) {
            if (lm.func_wasm_idx[fi] == UINT32_MAX) {
                pir_diag_error(diag, al->src_line, 0u,
                               "%s: cannot export alias '@%s' to unresolved function '@%s'",
                               wasm_arch_tag(lm.is_mem64),
                               strip_raw_prefix(al->name), strip_raw_prefix(al->target));
                goto fail;
            }
            if (!wasm_add_export(&lm, al->name, WASM_EXPORT_FUNC,
                                 lm.func_wasm_idx[fi], al->src_line)) {
                goto fail;
            }
            continue;
        }
        uint32_t gi = find_global_id_by_name(&lm, al->target);
        if (gi != PIR_INVALID_ID) {
            uint32_t gidx = 0u;
            if (!wasm_ensure_global_export_idx(&lm, gi, al->src_line, &gidx)) goto fail;
            if (!wasm_add_export(&lm, al->name, WASM_EXPORT_GLOBAL, gidx, al->src_line)) {
                goto fail;
            }
            continue;
        }
        pir_diag_error(diag, al->src_line, 0u,
                       "%s: exported alias '@%s' targets undefined symbol '@%s'",
                       wasm_arch_tag(lm.is_mem64),
                       strip_raw_prefix(al->name), strip_raw_prefix(al->target));
        goto fail;
    }

    /* Phase 9: Finalize linear memory pages and shadow-stack top (1 MiB stack above data) */
    out_wm->data_end            = pir_frame_align_up_u64(lm.mem_cursor, 16u);
    uint64_t stack_bytes        = UINT64_C(1024) * UINT64_C(1024); /* 1 MiB shadow stack */
    out_wm->stack_top           = pir_frame_align_up_u64(out_wm->data_end + stack_bytes, 16u);
    out_wm->globals[0].init_val = (int64_t)out_wm->stack_top;
    if (lm.need_wasi_alloc) {
        out_wm->globals[lm.heap_def_idx].init_val = (int64_t)out_wm->stack_top;
    }
    out_wm->init_mem_pages      = (out_wm->stack_top + UINT64_C(65535)) / UINT64_C(65536);
    if (out_wm->init_mem_pages < 1u) out_wm->init_mem_pages = 1u;

    wasm_lower_mod_destroy(&lm);
    return true;

fail:
    wasm_lower_mod_destroy(&lm);
    wasm_module_destroy(out_wm);
    return false;
}
