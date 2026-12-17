/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/wasm/wasm_ir.h"
#include "obj/obj.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * LEB128 & WebAssembly Binary Encoding Helpers
 * ========================================================================= */

static void bb_uleb32(PirByteBuf *b, uint32_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7u;
        if (v != 0u) byte |= 0x80u;
        pir_bb_u8(b, byte);
    } while (v != 0u);
}

static void bb_uleb64(PirByteBuf *b, uint64_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7u;
        if (v != 0u) byte |= 0x80u;
        pir_bb_u8(b, byte);
    } while (v != 0u);
}

static void bb_sleb32(PirByteBuf *b, int32_t v) {
    bool more = true;
    while (more) {
        uint8_t byte = (uint8_t)((uint32_t)v & 0x7Fu);
        /* Portable arithmetic right shift by 7 */
        bool neg = (v < 0);
        uint32_t uv = (uint32_t)v;
        uv = (uv >> 7u) | (neg ? 0xFE000000u : 0u);
        v = (int32_t)uv;
        if ((v == 0 && (byte & 0x40u) == 0u) || (v == -1 && (byte & 0x40u) != 0u)) {
            more = false;
        } else {
            byte |= 0x80u;
        }
        pir_bb_u8(b, byte);
    }
}

static void bb_sleb64(PirByteBuf *b, int64_t v) {
    bool more = true;
    while (more) {
        uint8_t byte = (uint8_t)((uint64_t)v & 0x7Fu);
        bool neg = (v < 0);
        uint64_t uv = (uint64_t)v;
        uv = (uv >> 7u) | (neg ? UINT64_C(0xFE00000000000000) : UINT64_C(0));
        v = (int64_t)uv;
        if ((v == 0 && (byte & 0x40u) == 0u) || (v == -1 && (byte & 0x40u) != 0u)) {
            more = false;
        } else {
            byte |= 0x80u;
        }
        pir_bb_u8(b, byte);
    }
}

static void bb_wasm_str(PirByteBuf *b, const char *s) {
    uint32_t len = (uint32_t)strlen(s);
    bb_uleb32(b, len);
    if (len > 0u) pir_bb_append(b, s, len);
}

static void bb_wasm_section(PirByteBuf *out, uint8_t sec_id, const PirByteBuf *payload) {
    pir_bb_u8(out, sec_id);
    bb_uleb32(out, (uint32_t)payload->len);
    if (payload->len > 0u) pir_bb_append(out, payload->data, payload->len);
}

static void bb_memarg(PirByteBuf *b, const WasmInst *wi, bool is_mem64) {
    bb_uleb32(b, wi->mem_align);
    if (is_mem64) {
        bb_uleb64(b, wi->mem_offset);
    } else {
        bb_uleb32(b, (uint32_t)wi->mem_offset);
    }
}

static void encode_inst(PirByteBuf *b, const WasmInst *wi, bool is_mem64) {
    switch (wi->op) {
        case WASM_OP_UNREACHABLE: pir_bb_u8(b, 0x00u); break;
        case WASM_OP_NOP:         pir_bb_u8(b, 0x01u); break;
        case WASM_OP_BLOCK:       pir_bb_u8(b, 0x02u); pir_bb_u8(b, (uint8_t)wi->block_type); break;
        case WASM_OP_LOOP:        pir_bb_u8(b, 0x03u); pir_bb_u8(b, (uint8_t)wi->block_type); break;
        case WASM_OP_IF:          pir_bb_u8(b, 0x04u); pir_bb_u8(b, (uint8_t)wi->block_type); break;
        case WASM_OP_ELSE:        pir_bb_u8(b, 0x05u); break;
        case WASM_OP_END:         pir_bb_u8(b, 0x0Bu); break;
        case WASM_OP_BR:          pir_bb_u8(b, 0x0Cu); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_BR_IF:       pir_bb_u8(b, 0x0Du); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_BR_TABLE:
            pir_bb_u8(b, 0x0Eu);
            bb_uleb32(b, wi->br_target_count);
            for (uint32_t i = 0u; i < wi->br_target_count; ++i) {
                bb_uleb32(b, wi->br_targets[i]);
            }
            bb_uleb32(b, wi->imm_u32);
            break;
        case WASM_OP_RETURN:        pir_bb_u8(b, 0x0Fu); break;
        case WASM_OP_CALL:          pir_bb_u8(b, 0x10u); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_CALL_INDIRECT: pir_bb_u8(b, 0x11u); bb_uleb32(b, wi->imm_u32); pir_bb_u8(b, 0x00u); break;

        case WASM_OP_DROP:       pir_bb_u8(b, 0x1Au); break;
        case WASM_OP_SELECT:     pir_bb_u8(b, 0x1Bu); break;
        case WASM_OP_LOCAL_GET:  pir_bb_u8(b, 0x20u); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_LOCAL_SET:  pir_bb_u8(b, 0x21u); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_LOCAL_TEE:  pir_bb_u8(b, 0x22u); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_GLOBAL_GET: pir_bb_u8(b, 0x23u); bb_uleb32(b, wi->imm_u32); break;
        case WASM_OP_GLOBAL_SET: pir_bb_u8(b, 0x24u); bb_uleb32(b, wi->imm_u32); break;

        case WASM_OP_I32_LOAD:     pir_bb_u8(b, 0x28u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD:     pir_bb_u8(b, 0x29u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_F32_LOAD:     pir_bb_u8(b, 0x2Au); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_F64_LOAD:     pir_bb_u8(b, 0x2Bu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_LOAD8_S:  pir_bb_u8(b, 0x2Cu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_LOAD8_U:  pir_bb_u8(b, 0x2Du); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_LOAD16_S: pir_bb_u8(b, 0x2Eu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_LOAD16_U: pir_bb_u8(b, 0x2Fu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD8_S:  pir_bb_u8(b, 0x30u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD8_U:  pir_bb_u8(b, 0x31u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD16_S: pir_bb_u8(b, 0x32u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD16_U: pir_bb_u8(b, 0x33u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD32_S: pir_bb_u8(b, 0x34u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_LOAD32_U: pir_bb_u8(b, 0x35u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_STORE:    pir_bb_u8(b, 0x36u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_STORE:    pir_bb_u8(b, 0x37u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_F32_STORE:    pir_bb_u8(b, 0x38u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_F64_STORE:    pir_bb_u8(b, 0x39u); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_STORE8:   pir_bb_u8(b, 0x3Au); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I32_STORE16:  pir_bb_u8(b, 0x3Bu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_STORE8:   pir_bb_u8(b, 0x3Cu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_STORE16:  pir_bb_u8(b, 0x3Du); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_I64_STORE32:  pir_bb_u8(b, 0x3Eu); bb_memarg(b, wi, is_mem64); break;
        case WASM_OP_MEMORY_SIZE:  pir_bb_u8(b, 0x3Fu); pir_bb_u8(b, 0x00u); break;
        case WASM_OP_MEMORY_GROW:  pir_bb_u8(b, 0x40u); pir_bb_u8(b, 0x00u); break;
        case WASM_OP_MEMORY_COPY:  pir_bb_u8(b, 0xFCu); bb_uleb32(b, 10u); pir_bb_u8(b, 0x00u); pir_bb_u8(b, 0x00u); break;
        case WASM_OP_MEMORY_FILL:  pir_bb_u8(b, 0xFCu); bb_uleb32(b, 11u); pir_bb_u8(b, 0x00u); break;

        case WASM_OP_I32_CONST: pir_bb_u8(b, 0x41u); bb_sleb32(b, wi->imm_i32); break;
        case WASM_OP_I64_CONST: pir_bb_u8(b, 0x42u); bb_sleb64(b, (int64_t)wi->imm_u64); break;
        case WASM_OP_F32_CONST: pir_bb_u8(b, 0x43u); pir_bb_u32_le(b, wi->imm_u32); break;
        case WASM_OP_F64_CONST: pir_bb_u8(b, 0x44u); pir_bb_u64_le(b, wi->imm_u64); break;

        case WASM_OP_I32_EQZ:  pir_bb_u8(b, 0x45u); break;
        case WASM_OP_I32_EQ:   pir_bb_u8(b, 0x46u); break;
        case WASM_OP_I32_NE:   pir_bb_u8(b, 0x47u); break;
        case WASM_OP_I32_LT_S: pir_bb_u8(b, 0x48u); break;
        case WASM_OP_I32_LT_U: pir_bb_u8(b, 0x49u); break;
        case WASM_OP_I32_GT_S: pir_bb_u8(b, 0x4Au); break;
        case WASM_OP_I32_GT_U: pir_bb_u8(b, 0x4Bu); break;
        case WASM_OP_I32_LE_S: pir_bb_u8(b, 0x4Cu); break;
        case WASM_OP_I32_LE_U: pir_bb_u8(b, 0x4Du); break;
        case WASM_OP_I32_GE_S: pir_bb_u8(b, 0x4Eu); break;
        case WASM_OP_I32_GE_U: pir_bb_u8(b, 0x4Fu); break;

        case WASM_OP_I64_EQZ:  pir_bb_u8(b, 0x50u); break;
        case WASM_OP_I64_EQ:   pir_bb_u8(b, 0x51u); break;
        case WASM_OP_I64_NE:   pir_bb_u8(b, 0x52u); break;
        case WASM_OP_I64_LT_S: pir_bb_u8(b, 0x53u); break;
        case WASM_OP_I64_LT_U: pir_bb_u8(b, 0x54u); break;
        case WASM_OP_I64_GT_S: pir_bb_u8(b, 0x55u); break;
        case WASM_OP_I64_GT_U: pir_bb_u8(b, 0x56u); break;
        case WASM_OP_I64_LE_S: pir_bb_u8(b, 0x57u); break;
        case WASM_OP_I64_LE_U: pir_bb_u8(b, 0x58u); break;
        case WASM_OP_I64_GE_S: pir_bb_u8(b, 0x59u); break;
        case WASM_OP_I64_GE_U: pir_bb_u8(b, 0x5Au); break;

        case WASM_OP_F32_EQ: pir_bb_u8(b, 0x5Bu); break;
        case WASM_OP_F32_NE: pir_bb_u8(b, 0x5Cu); break;
        case WASM_OP_F32_LT: pir_bb_u8(b, 0x5Du); break;
        case WASM_OP_F32_GT: pir_bb_u8(b, 0x5Eu); break;
        case WASM_OP_F32_LE: pir_bb_u8(b, 0x5Fu); break;
        case WASM_OP_F32_GE: pir_bb_u8(b, 0x60u); break;

        case WASM_OP_F64_EQ: pir_bb_u8(b, 0x61u); break;
        case WASM_OP_F64_NE: pir_bb_u8(b, 0x62u); break;
        case WASM_OP_F64_LT: pir_bb_u8(b, 0x63u); break;
        case WASM_OP_F64_GT: pir_bb_u8(b, 0x64u); break;
        case WASM_OP_F64_LE: pir_bb_u8(b, 0x65u); break;
        case WASM_OP_F64_GE: pir_bb_u8(b, 0x66u); break;

        case WASM_OP_I32_CLZ:    pir_bb_u8(b, 0x67u); break;
        case WASM_OP_I32_CTZ:    pir_bb_u8(b, 0x68u); break;
        case WASM_OP_I32_POPCNT: pir_bb_u8(b, 0x69u); break;
        case WASM_OP_I32_ADD:    pir_bb_u8(b, 0x6Au); break;
        case WASM_OP_I32_SUB:    pir_bb_u8(b, 0x6Bu); break;
        case WASM_OP_I32_MUL:    pir_bb_u8(b, 0x6Cu); break;
        case WASM_OP_I32_DIV_S:  pir_bb_u8(b, 0x6Du); break;
        case WASM_OP_I32_DIV_U:  pir_bb_u8(b, 0x6Eu); break;
        case WASM_OP_I32_REM_S:  pir_bb_u8(b, 0x6Fu); break;
        case WASM_OP_I32_REM_U:  pir_bb_u8(b, 0x70u); break;
        case WASM_OP_I32_AND:    pir_bb_u8(b, 0x71u); break;
        case WASM_OP_I32_OR:     pir_bb_u8(b, 0x72u); break;
        case WASM_OP_I32_XOR:    pir_bb_u8(b, 0x73u); break;
        case WASM_OP_I32_SHL:    pir_bb_u8(b, 0x74u); break;
        case WASM_OP_I32_SHR_S:  pir_bb_u8(b, 0x75u); break;
        case WASM_OP_I32_SHR_U:  pir_bb_u8(b, 0x76u); break;
        case WASM_OP_I32_ROTL:   pir_bb_u8(b, 0x77u); break;
        case WASM_OP_I32_ROTR:   pir_bb_u8(b, 0x78u); break;

        case WASM_OP_I64_CLZ:    pir_bb_u8(b, 0x79u); break;
        case WASM_OP_I64_CTZ:    pir_bb_u8(b, 0x7Au); break;
        case WASM_OP_I64_POPCNT: pir_bb_u8(b, 0x7Bu); break;
        case WASM_OP_I64_ADD:    pir_bb_u8(b, 0x7Cu); break;
        case WASM_OP_I64_SUB:    pir_bb_u8(b, 0x7Du); break;
        case WASM_OP_I64_MUL:    pir_bb_u8(b, 0x7Eu); break;
        case WASM_OP_I64_DIV_S:  pir_bb_u8(b, 0x7Fu); break;
        case WASM_OP_I64_DIV_U:  pir_bb_u8(b, 0x80u); break;
        case WASM_OP_I64_REM_S:  pir_bb_u8(b, 0x81u); break;
        case WASM_OP_I64_REM_U:  pir_bb_u8(b, 0x82u); break;
        case WASM_OP_I64_AND:    pir_bb_u8(b, 0x83u); break;
        case WASM_OP_I64_OR:     pir_bb_u8(b, 0x84u); break;
        case WASM_OP_I64_XOR:    pir_bb_u8(b, 0x85u); break;
        case WASM_OP_I64_SHL:    pir_bb_u8(b, 0x86u); break;
        case WASM_OP_I64_SHR_S:  pir_bb_u8(b, 0x87u); break;
        case WASM_OP_I64_SHR_U:  pir_bb_u8(b, 0x88u); break;
        case WASM_OP_I64_ROTL:   pir_bb_u8(b, 0x89u); break;
        case WASM_OP_I64_ROTR:   pir_bb_u8(b, 0x8Au); break;

        case WASM_OP_F32_ABS:      pir_bb_u8(b, 0x8Bu); break;
        case WASM_OP_F32_NEG:      pir_bb_u8(b, 0x8Cu); break;
        case WASM_OP_F32_CEIL:     pir_bb_u8(b, 0x8Du); break;
        case WASM_OP_F32_FLOOR:    pir_bb_u8(b, 0x8Eu); break;
        case WASM_OP_F32_TRUNC:    pir_bb_u8(b, 0x8Fu); break;
        case WASM_OP_F32_NEAREST:  pir_bb_u8(b, 0x90u); break;
        case WASM_OP_F32_SQRT:     pir_bb_u8(b, 0x91u); break;
        case WASM_OP_F32_ADD:      pir_bb_u8(b, 0x92u); break;
        case WASM_OP_F32_SUB:      pir_bb_u8(b, 0x93u); break;
        case WASM_OP_F32_MUL:      pir_bb_u8(b, 0x94u); break;
        case WASM_OP_F32_DIV:      pir_bb_u8(b, 0x95u); break;
        case WASM_OP_F32_MIN:      pir_bb_u8(b, 0x96u); break;
        case WASM_OP_F32_MAX:      pir_bb_u8(b, 0x97u); break;
        case WASM_OP_F32_COPYSIGN: pir_bb_u8(b, 0x98u); break;

        case WASM_OP_F64_ABS:      pir_bb_u8(b, 0x99u); break;
        case WASM_OP_F64_NEG:      pir_bb_u8(b, 0x9Au); break;
        case WASM_OP_F64_CEIL:     pir_bb_u8(b, 0x9Bu); break;
        case WASM_OP_F64_FLOOR:    pir_bb_u8(b, 0x9Cu); break;
        case WASM_OP_F64_TRUNC:    pir_bb_u8(b, 0x9Du); break;
        case WASM_OP_F64_NEAREST:  pir_bb_u8(b, 0x9Eu); break;
        case WASM_OP_F64_SQRT:     pir_bb_u8(b, 0x9Fu); break;
        case WASM_OP_F64_ADD:      pir_bb_u8(b, 0xA0u); break;
        case WASM_OP_F64_SUB:      pir_bb_u8(b, 0xA1u); break;
        case WASM_OP_F64_MUL:      pir_bb_u8(b, 0xA2u); break;
        case WASM_OP_F64_DIV:      pir_bb_u8(b, 0xA3u); break;
        case WASM_OP_F64_MIN:      pir_bb_u8(b, 0xA4u); break;
        case WASM_OP_F64_MAX:      pir_bb_u8(b, 0xA5u); break;
        case WASM_OP_F64_COPYSIGN: pir_bb_u8(b, 0xA6u); break;

        case WASM_OP_I32_WRAP_I64:        pir_bb_u8(b, 0xA7u); break;
        case WASM_OP_I32_TRUNC_F32_S:     pir_bb_u8(b, 0xA8u); break;
        case WASM_OP_I32_TRUNC_F32_U:     pir_bb_u8(b, 0xA9u); break;
        case WASM_OP_I32_TRUNC_F64_S:     pir_bb_u8(b, 0xAAu); break;
        case WASM_OP_I32_TRUNC_F64_U:     pir_bb_u8(b, 0xABu); break;
        case WASM_OP_I64_EXTEND_I32_S:    pir_bb_u8(b, 0xACu); break;
        case WASM_OP_I64_EXTEND_I32_U:    pir_bb_u8(b, 0xADu); break;
        case WASM_OP_I64_TRUNC_F32_S:     pir_bb_u8(b, 0xAEu); break;
        case WASM_OP_I64_TRUNC_F32_U:     pir_bb_u8(b, 0xAFu); break;
        case WASM_OP_I64_TRUNC_F64_S:     pir_bb_u8(b, 0xB0u); break;
        case WASM_OP_I64_TRUNC_F64_U:     pir_bb_u8(b, 0xB1u); break;
        case WASM_OP_F32_CONVERT_I32_S:   pir_bb_u8(b, 0xB2u); break;
        case WASM_OP_F32_CONVERT_I32_U:   pir_bb_u8(b, 0xB3u); break;
        case WASM_OP_F32_CONVERT_I64_S:   pir_bb_u8(b, 0xB4u); break;
        case WASM_OP_F32_CONVERT_I64_U:   pir_bb_u8(b, 0xB5u); break;
        case WASM_OP_F32_DEMOTE_F64:      pir_bb_u8(b, 0xB6u); break;
        case WASM_OP_F64_CONVERT_I32_S:   pir_bb_u8(b, 0xB7u); break;
        case WASM_OP_F64_CONVERT_I32_U:   pir_bb_u8(b, 0xB8u); break;
        case WASM_OP_F64_CONVERT_I64_S:   pir_bb_u8(b, 0xB9u); break;
        case WASM_OP_F64_CONVERT_I64_U:   pir_bb_u8(b, 0xBAu); break;
        case WASM_OP_F64_PROMOTE_F32:     pir_bb_u8(b, 0xBBu); break;
        case WASM_OP_I32_REINTERPRET_F32: pir_bb_u8(b, 0xBCu); break;
        case WASM_OP_I64_REINTERPRET_F64: pir_bb_u8(b, 0xBDu); break;
        case WASM_OP_F32_REINTERPRET_I32: pir_bb_u8(b, 0xBEu); break;
        case WASM_OP_F64_REINTERPRET_I64: pir_bb_u8(b, 0xBFu); break;

        case WASM_OP_I32_TRUNC_SAT_F32_S: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 0u); break;
        case WASM_OP_I32_TRUNC_SAT_F32_U: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 1u); break;
        case WASM_OP_I32_TRUNC_SAT_F64_S: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 2u); break;
        case WASM_OP_I32_TRUNC_SAT_F64_U: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 3u); break;
        case WASM_OP_I64_TRUNC_SAT_F32_S: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 4u); break;
        case WASM_OP_I64_TRUNC_SAT_F32_U: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 5u); break;
        case WASM_OP_I64_TRUNC_SAT_F64_S: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 6u); break;
        case WASM_OP_I64_TRUNC_SAT_F64_U: pir_bb_u8(b, 0xFCu); bb_uleb32(b, 7u); break;
    }
}

bool pir_wasm_write_bin(const WasmModule *wm, const char *output_path, PirDiag *diag) {
    PirByteBuf out = { NULL, 0u, 0u };
    PirByteBuf sec = { NULL, 0u, 0u };

    /* Magic "\0asm" + Version 1 */
    static const uint8_t HEADER[8] = { 0x00u, 0x61u, 0x73u, 0x6Du, 0x01u, 0x00u, 0x00u, 0x00u };
    pir_bb_append(&out, HEADER, 8u);

    /* Section 1: Type */
    if (wm->type_count > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, wm->type_count);
        for (uint32_t i = 0u; i < wm->type_count; ++i) {
            const WasmTypeSig *t = &wm->types[i];
            pir_bb_u8(&sec, 0x60u);
            bb_uleb32(&sec, t->param_count);
            for (uint32_t k = 0u; k < t->param_count; ++k) {
                pir_bb_u8(&sec, (uint8_t)t->params[k]);
            }
            if (t->has_result) {
                pir_bb_u8(&sec, 1u);
                pir_bb_u8(&sec, (uint8_t)t->result);
            } else {
                pir_bb_u8(&sec, 0u);
            }
        }
        bb_wasm_section(&out, 1u, &sec);
    }

    /* Section 2: Import */
    uint32_t total_imports = wm->import_count + wm->import_global_count;
    if (total_imports > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, total_imports);
        for (uint32_t i = 0u; i < wm->import_count; ++i) {
            const WasmImportFunc *imp = &wm->imports[i];
            bb_wasm_str(&sec, imp->mod_name);
            bb_wasm_str(&sec, imp->field_name);
            pir_bb_u8(&sec, 0x00u); /* func import */
            bb_uleb32(&sec, imp->type_idx);
        }
        for (uint32_t i = 0u; i < wm->import_global_count; ++i) {
            const WasmImportGlobal *ig = &wm->import_globals[i];
            bb_wasm_str(&sec, ig->mod_name);
            bb_wasm_str(&sec, ig->field_name);
            pir_bb_u8(&sec, 0x03u); /* global import */
            pir_bb_u8(&sec, (uint8_t)ig->val_type);
            pir_bb_u8(&sec, ig->is_mutable ? 0x01u : 0x00u);
        }
        bb_wasm_section(&out, 2u, &sec);
    }

    /* Section 3: Function */
    if (wm->func_count > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, wm->func_count);
        for (uint32_t i = 0u; i < wm->func_count; ++i) {
            bb_uleb32(&sec, wm->funcs[i].type_idx);
        }
        bb_wasm_section(&out, 3u, &sec);
    }

    /* Section 4: Table (funcref for indirect calls) */
    if (wm->table_func_count > 0u || wm->has_indirect_call) {
        sec.len = 0u;
        bb_uleb32(&sec, 1u);
        pir_bb_u8(&sec, 0x70u); /* funcref */
        pir_bb_u8(&sec, 0x00u); /* min-only limit */
        bb_uleb32(&sec, 1u + wm->table_func_count);
        bb_wasm_section(&out, 4u, &sec);
    }

    /* Section 5: Memory */
    {
        sec.len = 0u;
        bb_uleb32(&sec, 1u);
        if (wm->is_mem64) {
            pir_bb_u8(&sec, 0x04u); /* memory64, min-only limit */
            bb_uleb64(&sec, wm->init_mem_pages);
        } else {
            pir_bb_u8(&sec, 0x00u); /* memory32, min-only limit */
            bb_uleb32(&sec, (uint32_t)wm->init_mem_pages);
        }
        bb_wasm_section(&out, 5u, &sec);
    }

    /* Section 6: Global ($__stack_pointer, $__heap_ptr, and exported data addresses) */
    if (wm->global_count > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, wm->global_count);
        for (uint32_t i = 0u; i < wm->global_count; ++i) {
            const WasmGlobalDef *gd = &wm->globals[i];
            pir_bb_u8(&sec, (uint8_t)gd->val_type);
            pir_bb_u8(&sec, gd->is_mutable ? 0x01u : 0x00u);
            if (gd->val_type == WASM_VAL_I64) {
                pir_bb_u8(&sec, 0x42u); /* i64.const */
                bb_sleb64(&sec, gd->init_val);
            } else {
                pir_bb_u8(&sec, 0x41u); /* i32.const */
                bb_sleb32(&sec, (int32_t)gd->init_val);
            }
            pir_bb_u8(&sec, 0x0Bu); /* end */
        }
        bb_wasm_section(&out, 6u, &sec);
    }

    /* Section 7: Export */
    if (wm->export_count > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, wm->export_count);
        for (uint32_t i = 0u; i < wm->export_count; ++i) {
            const WasmExport *ex = &wm->exports[i];
            bb_wasm_str(&sec, ex->name);
            pir_bb_u8(&sec, (uint8_t)ex->kind);
            bb_uleb32(&sec, ex->index);
        }
        bb_wasm_section(&out, 7u, &sec);
    }

    /* Section 9: Element (populate funcref table starting at index 1) */
    if (wm->table_func_count > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, 1u);
        pir_bb_u8(&sec, 0x00u); /* active segment on table 0 */
        pir_bb_u8(&sec, 0x41u); /* i32.const 1 */
        bb_sleb32(&sec, 1);
        pir_bb_u8(&sec, 0x0Bu); /* end */
        bb_uleb32(&sec, wm->table_func_count);
        for (uint32_t i = 0u; i < wm->table_func_count; ++i) {
            bb_uleb32(&sec, wm->table_funcs[i]);
        }
        bb_wasm_section(&out, 9u, &sec);
    }

    /* Section 10: Code */
    if (wm->func_count > 0u) {
        PirByteBuf body = { NULL, 0u, 0u };
        sec.len = 0u;
        bb_uleb32(&sec, wm->func_count);
        for (uint32_t i = 0u; i < wm->func_count; ++i) {
            const WasmFuncDef *wf = &wm->funcs[i];
            body.len = 0u;

            /* Count RLE-compressed local groups */
            uint32_t groups = 0u;
            for (uint32_t k = 0u; k < wf->local_count; ) {
                WasmValType vt = wf->locals[k];
                while (k < wf->local_count && wf->locals[k] == vt) k++;
                groups++;
            }
            bb_uleb32(&body, groups);
            for (uint32_t k = 0u; k < wf->local_count; ) {
                WasmValType vt = wf->locals[k];
                uint32_t run = 0u;
                while (k < wf->local_count && wf->locals[k] == vt) { k++; run++; }
                bb_uleb32(&body, run);
                pir_bb_u8(&body, (uint8_t)vt);
            }

            /* Function bytecode + end */
            for (uint32_t k = 0u; k < wf->inst_count; ++k) {
                encode_inst(&body, &wf->insts[k], wm->is_mem64);
            }
            pir_bb_u8(&body, 0x0Bu);

            bb_uleb32(&sec, (uint32_t)body.len);
            pir_bb_append(&sec, body.data, body.len);
        }
        free(body.data);
        bb_wasm_section(&out, 10u, &sec);
    }

    /* Section 11: Data */
    if (wm->data_seg_count > 0u) {
        sec.len = 0u;
        bb_uleb32(&sec, wm->data_seg_count);
        for (uint32_t i = 0u; i < wm->data_seg_count; ++i) {
            const WasmDataSeg *seg = &wm->data_segs[i];
            pir_bb_u8(&sec, 0x00u); /* active segment on memory 0 */
            if (wm->is_mem64) {
                pir_bb_u8(&sec, 0x42u); /* i64.const offset */
                bb_sleb64(&sec, (int64_t)seg->mem_offset);
            } else {
                pir_bb_u8(&sec, 0x41u); /* i32.const offset */
                bb_sleb32(&sec, (int32_t)(uint32_t)seg->mem_offset);
            }
            pir_bb_u8(&sec, 0x0Bu); /* end */
            bb_uleb32(&sec, seg->len);
            if (seg->len > 0u) pir_bb_append(&sec, seg->bytes, seg->len);
        }
        bb_wasm_section(&out, 11u, &sec);
    }

    bool ok = pir_obj_write_file(output_path, out.data, out.len);
    if (!ok) {
        pir_diag_error(diag, 0u, 0u, "%s: failed to write '%s'",
                       wm->is_mem64 ? "wasm64" : "wasm32", output_path);
    }
    free(sec.data);
    free(out.data);
    return ok;
}

bool pir_wasm_emit_wasm(const PirModule *mod, const PirTargetSpec *target,
                        const char *output_path, PirDiag *diag) {
    WasmModule wm;
    if (!pir_wasm_lower_module(mod, target, &wm, diag)) return false;
    bool ok = pir_wasm_write_bin(&wm, output_path, diag);
    wasm_module_destroy(&wm);
    return ok;
}
