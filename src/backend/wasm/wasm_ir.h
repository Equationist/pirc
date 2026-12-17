/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_WASM_IR_H
#define PIR_BACKEND_WASM_IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "common/diag.h"
#include "ir/ir.h"

/* =========================================================================
 * Structured WebAssembly 1.0 / 2.0 Intermediate Representation
 * Shared by both WAT text emitter (-S) and Wasm binary emitter (-c).
 * ========================================================================= */

typedef enum {
    WASM_VAL_I32 = 0x7F,
    WASM_VAL_I64 = 0x7E,
    WASM_VAL_F32 = 0x7D,
    WASM_VAL_F64 = 0x7C
} WasmValType;

typedef enum {
    WASM_BLOCK_VOID = 0x40,
    WASM_BLOCK_I32  = 0x7F,
    WASM_BLOCK_I64  = 0x7E,
    WASM_BLOCK_F32  = 0x7D,
    WASM_BLOCK_F64  = 0x7C
} WasmBlockType;

typedef enum {
    /* Control */
    WASM_OP_UNREACHABLE = 0,
    WASM_OP_NOP,
    WASM_OP_BLOCK,
    WASM_OP_LOOP,
    WASM_OP_IF,
    WASM_OP_ELSE,
    WASM_OP_END,
    WASM_OP_BR,
    WASM_OP_BR_IF,
    WASM_OP_BR_TABLE,
    WASM_OP_RETURN,
    WASM_OP_CALL,
    WASM_OP_CALL_INDIRECT,

    /* Parametric */
    WASM_OP_DROP,
    WASM_OP_SELECT,

    /* Variables */
    WASM_OP_LOCAL_GET,
    WASM_OP_LOCAL_SET,
    WASM_OP_LOCAL_TEE,
    WASM_OP_GLOBAL_GET,
    WASM_OP_GLOBAL_SET,

    /* Linear Memory Loads & Stores */
    WASM_OP_I32_LOAD,
    WASM_OP_I64_LOAD,
    WASM_OP_F32_LOAD,
    WASM_OP_F64_LOAD,
    WASM_OP_I32_LOAD8_S,
    WASM_OP_I32_LOAD8_U,
    WASM_OP_I32_LOAD16_S,
    WASM_OP_I32_LOAD16_U,
    WASM_OP_I64_LOAD8_S,
    WASM_OP_I64_LOAD8_U,
    WASM_OP_I64_LOAD16_S,
    WASM_OP_I64_LOAD16_U,
    WASM_OP_I64_LOAD32_S,
    WASM_OP_I64_LOAD32_U,
    WASM_OP_I32_STORE,
    WASM_OP_I64_STORE,
    WASM_OP_F32_STORE,
    WASM_OP_F64_STORE,
    WASM_OP_I32_STORE8,
    WASM_OP_I32_STORE16,
    WASM_OP_I64_STORE8,
    WASM_OP_I64_STORE16,
    WASM_OP_I64_STORE32,
    WASM_OP_MEMORY_SIZE,
    WASM_OP_MEMORY_GROW,
    WASM_OP_MEMORY_COPY,
    WASM_OP_MEMORY_FILL,

    /* Constants */
    WASM_OP_I32_CONST,
    WASM_OP_I64_CONST,
    WASM_OP_F32_CONST,
    WASM_OP_F64_CONST,

    /* i32 Comparisons */
    WASM_OP_I32_EQZ,
    WASM_OP_I32_EQ,
    WASM_OP_I32_NE,
    WASM_OP_I32_LT_S,
    WASM_OP_I32_LT_U,
    WASM_OP_I32_GT_S,
    WASM_OP_I32_GT_U,
    WASM_OP_I32_LE_S,
    WASM_OP_I32_LE_U,
    WASM_OP_I32_GE_S,
    WASM_OP_I32_GE_U,

    /* i64 Comparisons */
    WASM_OP_I64_EQZ,
    WASM_OP_I64_EQ,
    WASM_OP_I64_NE,
    WASM_OP_I64_LT_S,
    WASM_OP_I64_LT_U,
    WASM_OP_I64_GT_S,
    WASM_OP_I64_GT_U,
    WASM_OP_I64_LE_S,
    WASM_OP_I64_LE_U,
    WASM_OP_I64_GE_S,
    WASM_OP_I64_GE_U,

    /* f32 Comparisons */
    WASM_OP_F32_EQ,
    WASM_OP_F32_NE,
    WASM_OP_F32_LT,
    WASM_OP_F32_GT,
    WASM_OP_F32_LE,
    WASM_OP_F32_GE,

    /* f64 Comparisons */
    WASM_OP_F64_EQ,
    WASM_OP_F64_NE,
    WASM_OP_F64_LT,
    WASM_OP_F64_GT,
    WASM_OP_F64_LE,
    WASM_OP_F64_GE,

    /* i32 Arithmetic & Bitwise */
    WASM_OP_I32_CLZ,
    WASM_OP_I32_CTZ,
    WASM_OP_I32_POPCNT,
    WASM_OP_I32_ADD,
    WASM_OP_I32_SUB,
    WASM_OP_I32_MUL,
    WASM_OP_I32_DIV_S,
    WASM_OP_I32_DIV_U,
    WASM_OP_I32_REM_S,
    WASM_OP_I32_REM_U,
    WASM_OP_I32_AND,
    WASM_OP_I32_OR,
    WASM_OP_I32_XOR,
    WASM_OP_I32_SHL,
    WASM_OP_I32_SHR_S,
    WASM_OP_I32_SHR_U,
    WASM_OP_I32_ROTL,
    WASM_OP_I32_ROTR,

    /* i64 Arithmetic & Bitwise */
    WASM_OP_I64_CLZ,
    WASM_OP_I64_CTZ,
    WASM_OP_I64_POPCNT,
    WASM_OP_I64_ADD,
    WASM_OP_I64_SUB,
    WASM_OP_I64_MUL,
    WASM_OP_I64_DIV_S,
    WASM_OP_I64_DIV_U,
    WASM_OP_I64_REM_S,
    WASM_OP_I64_REM_U,
    WASM_OP_I64_AND,
    WASM_OP_I64_OR,
    WASM_OP_I64_XOR,
    WASM_OP_I64_SHL,
    WASM_OP_I64_SHR_S,
    WASM_OP_I64_SHR_U,
    WASM_OP_I64_ROTL,
    WASM_OP_I64_ROTR,

    /* f32 Numeric */
    WASM_OP_F32_ABS,
    WASM_OP_F32_NEG,
    WASM_OP_F32_CEIL,
    WASM_OP_F32_FLOOR,
    WASM_OP_F32_TRUNC,
    WASM_OP_F32_NEAREST,
    WASM_OP_F32_SQRT,
    WASM_OP_F32_ADD,
    WASM_OP_F32_SUB,
    WASM_OP_F32_MUL,
    WASM_OP_F32_DIV,
    WASM_OP_F32_MIN,
    WASM_OP_F32_MAX,
    WASM_OP_F32_COPYSIGN,

    /* f64 Numeric */
    WASM_OP_F64_ABS,
    WASM_OP_F64_NEG,
    WASM_OP_F64_CEIL,
    WASM_OP_F64_FLOOR,
    WASM_OP_F64_TRUNC,
    WASM_OP_F64_NEAREST,
    WASM_OP_F64_SQRT,
    WASM_OP_F64_ADD,
    WASM_OP_F64_SUB,
    WASM_OP_F64_MUL,
    WASM_OP_F64_DIV,
    WASM_OP_F64_MIN,
    WASM_OP_F64_MAX,
    WASM_OP_F64_COPYSIGN,

    /* Conversions & Reinterprets */
    WASM_OP_I32_WRAP_I64,
    WASM_OP_I32_TRUNC_F32_S,
    WASM_OP_I32_TRUNC_F32_U,
    WASM_OP_I32_TRUNC_F64_S,
    WASM_OP_I32_TRUNC_F64_U,
    WASM_OP_I64_EXTEND_I32_S,
    WASM_OP_I64_EXTEND_I32_U,
    WASM_OP_I64_TRUNC_F32_S,
    WASM_OP_I64_TRUNC_F32_U,
    WASM_OP_I64_TRUNC_F64_S,
    WASM_OP_I64_TRUNC_F64_U,
    WASM_OP_F32_CONVERT_I32_S,
    WASM_OP_F32_CONVERT_I32_U,
    WASM_OP_F32_CONVERT_I64_S,
    WASM_OP_F32_CONVERT_I64_U,
    WASM_OP_F32_DEMOTE_F64,
    WASM_OP_F64_CONVERT_I32_S,
    WASM_OP_F64_CONVERT_I32_U,
    WASM_OP_F64_CONVERT_I64_S,
    WASM_OP_F64_CONVERT_I64_U,
    WASM_OP_F64_PROMOTE_F32,
    WASM_OP_I32_REINTERPRET_F32,
    WASM_OP_I64_REINTERPRET_F64,
    WASM_OP_F32_REINTERPRET_I32,
    WASM_OP_F64_REINTERPRET_I64,

    /* Non-trapping saturating float-to-int (0xFC prefix) */
    WASM_OP_I32_TRUNC_SAT_F32_S,
    WASM_OP_I32_TRUNC_SAT_F32_U,
    WASM_OP_I32_TRUNC_SAT_F64_S,
    WASM_OP_I32_TRUNC_SAT_F64_U,
    WASM_OP_I64_TRUNC_SAT_F32_S,
    WASM_OP_I64_TRUNC_SAT_F32_U,
    WASM_OP_I64_TRUNC_SAT_F64_S,
    WASM_OP_I64_TRUNC_SAT_F64_U
} WasmOp;

typedef struct {
    WasmOp        op;
    WasmBlockType block_type;   /* For BLOCK / LOOP / IF */
    uint32_t      mem_align;    /* log2(alignment) for LOAD / STORE */
    uint64_t      mem_offset;   /* Byte offset for LOAD / STORE */
    uint32_t      imm_u32;      /* index, f32 bits, br depth, or br_table default */
    int32_t       imm_i32;      /* i32.const */
    uint64_t      imm_u64;      /* i64.const (as u64) or f64 bits */
    uint32_t     *br_targets;   /* Owned by WasmModule arena/pool for BR_TABLE */
    uint32_t      br_target_count;
} WasmInst;

typedef struct {
    WasmValType *params;
    uint32_t     param_count;
    bool         has_result;
    WasmValType  result;
} WasmTypeSig;

typedef struct {
    const char *mod_name;       /* "env" */
    const char *field_name;
    uint32_t    type_idx;
    uint32_t    func_idx;       /* Global Wasm function index (0..import_count-1) */
} WasmImportFunc;

typedef struct {
    const char *mod_name;       /* "env" */
    const char *field_name;
    WasmValType val_type;
    bool        is_mutable;
    uint32_t    global_idx;     /* Global Wasm global index (0..import_global_count-1) */
} WasmImportGlobal;

typedef struct {
    const char *name;
    WasmValType val_type;
    bool        is_mutable;
    int64_t     init_val;
    uint32_t    global_idx;     /* Global Wasm global index (import_global_count + def_idx) */
} WasmGlobalDef;

typedef struct {
    const char *name;
    uint32_t    type_idx;
    uint32_t    func_idx;       /* Global Wasm function index (import_count + def_idx) */
    WasmValType *locals;        /* Non-parameter locals */
    uint32_t     local_count;
    uint32_t     local_cap;
    WasmInst    *insts;
    uint32_t     inst_count;
    uint32_t     inst_cap;
} WasmFuncDef;

typedef enum {
    WASM_EXPORT_FUNC   = 0x00,
    WASM_EXPORT_TABLE  = 0x01,
    WASM_EXPORT_MEMORY = 0x02,
    WASM_EXPORT_GLOBAL = 0x03
} WasmExportKind;

typedef struct {
    const char    *name;
    WasmExportKind kind;
    uint32_t       index;
} WasmExport;

typedef struct {
    uint64_t mem_offset;
    uint8_t *bytes;
    uint32_t len;
    uint32_t cap;
} WasmDataSeg;

typedef struct {
    bool            is_mem64;        /* true for wasm64 (Memory64: i64 linear memory) */
    bool            is_wasi;         /* true for WASI preview1 target */

    WasmTypeSig    *types;
    uint32_t        type_count;
    uint32_t        type_cap;

    WasmImportFunc   *imports;
    uint32_t          import_count;
    uint32_t          import_cap;

    WasmImportGlobal *import_globals;
    uint32_t          import_global_count;
    uint32_t          import_global_cap;

    WasmGlobalDef    *globals;
    uint32_t          global_count;
    uint32_t          global_cap;
    uint32_t          sp_global_idx;   /* Global index of $__stack_pointer */
    uint32_t          heap_global_idx; /* Global index of $__heap_ptr (UINT32_MAX if unused) */

    WasmFuncDef    *funcs;
    uint32_t        func_count;
    uint32_t        func_cap;

    WasmExport     *exports;
    uint32_t        export_count;
    uint32_t        export_cap;

    /* Indirect call funcref table entries (table slot i+1 -> func_idx; slot 0 is null). */
    uint32_t       *table_funcs;
    uint32_t        table_func_count;
    uint32_t        table_func_cap;
    bool            has_indirect_call;

    WasmDataSeg    *data_segs;
    uint32_t        data_seg_count;
    uint32_t        data_seg_cap;

    uint64_t        init_mem_pages;  /* Initial 64 KiB pages for linear memory */
    uint64_t        stack_top;       /* Initial value of $__stack_pointer (global 0) */
    uint64_t        data_end;        /* End of static globals / rodata / bss */

    /* Heap-owned br_table target arrays freed on wasm_module_destroy */
    uint32_t      **br_pools;
    uint32_t        br_pool_count;
    uint32_t        br_pool_cap;
} WasmModule;

void wasm_module_destroy(WasmModule *wm);
bool pir_wasm_lower_module(const PirModule *mod, const PirTargetSpec *target,
                           WasmModule *out_wm, PirDiag *diag);
bool pir_wasm_write_wat(const WasmModule *wm, FILE *out);
bool pir_wasm_write_bin(const WasmModule *wm, const char *output_path, PirDiag *diag);

/* Top-level entry points called from asm_common.c */
bool pir_wasm_emit_wat(const PirModule *mod, const PirTargetSpec *target,
                       FILE *out, PirDiag *diag);
bool pir_wasm_emit_wasm(const PirModule *mod, const PirTargetSpec *target,
                        const char *output_path, PirDiag *diag);

#endif /* PIR_BACKEND_WASM_IR_H */
