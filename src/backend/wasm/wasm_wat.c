/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/wasm/wasm_ir.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

static const char *valtype_str(WasmValType vt) {
    switch (vt) {
        case WASM_VAL_I32: return "i32";
        case WASM_VAL_I64: return "i64";
        case WASM_VAL_F32: return "f32";
        case WASM_VAL_F64: return "f64";
    }
    return "i32";
}

static void wat_write_str(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; p && *p; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', out);
            fputc((int)*p, out);
        } else if (*p >= 0x20u && *p <= 0x7Eu) {
            fputc((int)*p, out);
        } else {
            fprintf(out, "\\%02x", (unsigned)*p);
        }
    }
    fputc('"', out);
}

static void wat_write_comment_name(FILE *out, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; p && *p; ++p) {
        if (*p < 0x20u || *p > 0x7Eu || *p == ';' || *p == '(' || *p == ')') {
            fputc('_', out);
        } else {
            fputc((int)*p, out);
        }
    }
}

static void wat_write_bytes(FILE *out, const uint8_t *bytes, uint32_t len) {
    fputc('"', out);
    for (uint32_t i = 0u; i < len; ++i) {
        uint8_t b = bytes[i];
        if (b == '"' || b == '\\') {
            fputc('\\', out);
            fputc((int)b, out);
        } else if (b >= 0x20u && b <= 0x7Eu) {
            fputc((int)b, out);
        } else {
            fprintf(out, "\\%02x", (unsigned)b);
        }
    }
    fputc('"', out);
}

static void wat_write_indent(FILE *out, uint32_t depth) {
    for (uint32_t i = 0u; i < depth; ++i) fputs("  ", out);
}

static void wat_write_f32(FILE *out, uint32_t bits) {
    uint32_t sign = (bits >> 31u) & 1u;
    uint32_t exp  = (bits >> 23u) & 0xFFu;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp == 0xFFu) {
        if (sign) fputc('-', out);
        if (mant == 0u) {
            fputs("inf", out);
        } else {
            fprintf(out, "nan:0x%" PRIx32, mant);
        }
        return;
    }
    float fv = 0.0f;
    memcpy(&fv, &bits, 4u);
    fprintf(out, "%a", (double)fv);
}

static void wat_write_f64(FILE *out, uint64_t bits) {
    uint64_t sign = (bits >> 63u) & 1u;
    uint64_t exp  = (bits >> 52u) & 0x7FFu;
    uint64_t mant = bits & UINT64_C(0xFFFFFFFFFFFFF);
    if (exp == 0x7FFu) {
        if (sign) fputc('-', out);
        if (mant == 0u) {
            fputs("inf", out);
        } else {
            fprintf(out, "nan:0x%" PRIx64, mant);
        }
        return;
    }
    double dv = 0.0;
    memcpy(&dv, &bits, 8u);
    fprintf(out, "%a", dv);
}

static void wat_write_block_type(FILE *out, WasmBlockType bt) {
    switch (bt) {
        case WASM_BLOCK_VOID: break;
        case WASM_BLOCK_I32:  fputs(" (result i32)", out); break;
        case WASM_BLOCK_I64:  fputs(" (result i64)", out); break;
        case WASM_BLOCK_F32:  fputs(" (result f32)", out); break;
        case WASM_BLOCK_F64:  fputs(" (result f64)", out); break;
    }
}

static void wat_write_mem_op(FILE *out, const char *mnem, const WasmInst *wi, uint32_t nat_log2) {
    fputs(mnem, out);
    if (wi->mem_offset > 0u) fprintf(out, " offset=%" PRIu64, wi->mem_offset);
    if (wi->mem_align != nat_log2) fprintf(out, " align=%" PRIu32, (uint32_t)(1u << wi->mem_align));
}

static void wat_write_inst(FILE *out, const WasmInst *wi, uint32_t *indent) {
    if (wi->op == WASM_OP_END || wi->op == WASM_OP_ELSE) {
        if (*indent > 2u) (*indent)--;
    }
    wat_write_indent(out, *indent);

    switch (wi->op) {
        case WASM_OP_UNREACHABLE: fputs("unreachable\n", out); break;
        case WASM_OP_NOP:         fputs("nop\n", out); break;
        case WASM_OP_BLOCK:
            fputs("block", out);
            wat_write_block_type(out, wi->block_type);
            fputc('\n', out);
            (*indent)++;
            break;
        case WASM_OP_LOOP:
            fputs("loop", out);
            wat_write_block_type(out, wi->block_type);
            fputc('\n', out);
            (*indent)++;
            break;
        case WASM_OP_IF:
            fputs("if", out);
            wat_write_block_type(out, wi->block_type);
            fputc('\n', out);
            (*indent)++;
            break;
        case WASM_OP_ELSE:
            fputs("else\n", out);
            (*indent)++;
            break;
        case WASM_OP_END:
            fputs("end\n", out);
            break;
        case WASM_OP_BR:    fprintf(out, "br %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_BR_IF: fprintf(out, "br_if %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_BR_TABLE:
            fputs("br_table", out);
            for (uint32_t i = 0u; i < wi->br_target_count; ++i) {
                fprintf(out, " %" PRIu32, wi->br_targets[i]);
            }
            fprintf(out, " %" PRIu32 "\n", wi->imm_u32);
            break;
        case WASM_OP_RETURN:        fputs("return\n", out); break;
        case WASM_OP_CALL:          fprintf(out, "call %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_CALL_INDIRECT: fprintf(out, "call_indirect (type %" PRIu32 ")\n", wi->imm_u32); break;
        case WASM_OP_DROP:          fputs("drop\n", out); break;
        case WASM_OP_SELECT:        fputs("select\n", out); break;
        case WASM_OP_LOCAL_GET:     fprintf(out, "local.get %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_LOCAL_SET:     fprintf(out, "local.set %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_LOCAL_TEE:     fprintf(out, "local.tee %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_GLOBAL_GET:    fprintf(out, "global.get %" PRIu32 "\n", wi->imm_u32); break;
        case WASM_OP_GLOBAL_SET:    fprintf(out, "global.set %" PRIu32 "\n", wi->imm_u32); break;

        case WASM_OP_I32_LOAD:     wat_write_mem_op(out, "i32.load",     wi, 2u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD:     wat_write_mem_op(out, "i64.load",     wi, 3u); fputc('\n', out); break;
        case WASM_OP_F32_LOAD:     wat_write_mem_op(out, "f32.load",     wi, 2u); fputc('\n', out); break;
        case WASM_OP_F64_LOAD:     wat_write_mem_op(out, "f64.load",     wi, 3u); fputc('\n', out); break;
        case WASM_OP_I32_LOAD8_S:  wat_write_mem_op(out, "i32.load8_s",  wi, 0u); fputc('\n', out); break;
        case WASM_OP_I32_LOAD8_U:  wat_write_mem_op(out, "i32.load8_u",  wi, 0u); fputc('\n', out); break;
        case WASM_OP_I32_LOAD16_S: wat_write_mem_op(out, "i32.load16_s", wi, 1u); fputc('\n', out); break;
        case WASM_OP_I32_LOAD16_U: wat_write_mem_op(out, "i32.load16_u", wi, 1u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD8_S:  wat_write_mem_op(out, "i64.load8_s",  wi, 0u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD8_U:  wat_write_mem_op(out, "i64.load8_u",  wi, 0u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD16_S: wat_write_mem_op(out, "i64.load16_s", wi, 1u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD16_U: wat_write_mem_op(out, "i64.load16_u", wi, 1u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD32_S: wat_write_mem_op(out, "i64.load32_s", wi, 2u); fputc('\n', out); break;
        case WASM_OP_I64_LOAD32_U: wat_write_mem_op(out, "i64.load32_u", wi, 2u); fputc('\n', out); break;
        case WASM_OP_I32_STORE:    wat_write_mem_op(out, "i32.store",    wi, 2u); fputc('\n', out); break;
        case WASM_OP_I64_STORE:    wat_write_mem_op(out, "i64.store",    wi, 3u); fputc('\n', out); break;
        case WASM_OP_F32_STORE:    wat_write_mem_op(out, "f32.store",    wi, 2u); fputc('\n', out); break;
        case WASM_OP_F64_STORE:    wat_write_mem_op(out, "f64.store",    wi, 3u); fputc('\n', out); break;
        case WASM_OP_I32_STORE8:   wat_write_mem_op(out, "i32.store8",   wi, 0u); fputc('\n', out); break;
        case WASM_OP_I32_STORE16:  wat_write_mem_op(out, "i32.store16",  wi, 1u); fputc('\n', out); break;
        case WASM_OP_I64_STORE8:   wat_write_mem_op(out, "i64.store8",   wi, 0u); fputc('\n', out); break;
        case WASM_OP_I64_STORE16:  wat_write_mem_op(out, "i64.store16",  wi, 1u); fputc('\n', out); break;
        case WASM_OP_I64_STORE32:  wat_write_mem_op(out, "i64.store32",  wi, 2u); fputc('\n', out); break;
        case WASM_OP_MEMORY_SIZE:  fputs("memory.size\n", out); break;
        case WASM_OP_MEMORY_GROW:  fputs("memory.grow\n", out); break;
        case WASM_OP_MEMORY_COPY:  fputs("memory.copy\n", out); break;
        case WASM_OP_MEMORY_FILL:  fputs("memory.fill\n", out); break;

        case WASM_OP_I32_CONST: fprintf(out, "i32.const %" PRId32 "\n", wi->imm_i32); break;
        case WASM_OP_I64_CONST: fprintf(out, "i64.const %" PRId64 "\n", (int64_t)wi->imm_u64); break;
        case WASM_OP_F32_CONST: fputs("f32.const ", out); wat_write_f32(out, wi->imm_u32); fputc('\n', out); break;
        case WASM_OP_F64_CONST: fputs("f64.const ", out); wat_write_f64(out, wi->imm_u64); fputc('\n', out); break;

        case WASM_OP_I32_EQZ:  fputs("i32.eqz\n", out); break;
        case WASM_OP_I32_EQ:   fputs("i32.eq\n", out); break;
        case WASM_OP_I32_NE:   fputs("i32.ne\n", out); break;
        case WASM_OP_I32_LT_S: fputs("i32.lt_s\n", out); break;
        case WASM_OP_I32_LT_U: fputs("i32.lt_u\n", out); break;
        case WASM_OP_I32_GT_S: fputs("i32.gt_s\n", out); break;
        case WASM_OP_I32_GT_U: fputs("i32.gt_u\n", out); break;
        case WASM_OP_I32_LE_S: fputs("i32.le_s\n", out); break;
        case WASM_OP_I32_LE_U: fputs("i32.le_u\n", out); break;
        case WASM_OP_I32_GE_S: fputs("i32.ge_s\n", out); break;
        case WASM_OP_I32_GE_U: fputs("i32.ge_u\n", out); break;

        case WASM_OP_I64_EQZ:  fputs("i64.eqz\n", out); break;
        case WASM_OP_I64_EQ:   fputs("i64.eq\n", out); break;
        case WASM_OP_I64_NE:   fputs("i64.ne\n", out); break;
        case WASM_OP_I64_LT_S: fputs("i64.lt_s\n", out); break;
        case WASM_OP_I64_LT_U: fputs("i64.lt_u\n", out); break;
        case WASM_OP_I64_GT_S: fputs("i64.gt_s\n", out); break;
        case WASM_OP_I64_GT_U: fputs("i64.gt_u\n", out); break;
        case WASM_OP_I64_LE_S: fputs("i64.le_s\n", out); break;
        case WASM_OP_I64_LE_U: fputs("i64.le_u\n", out); break;
        case WASM_OP_I64_GE_S: fputs("i64.ge_s\n", out); break;
        case WASM_OP_I64_GE_U: fputs("i64.ge_u\n", out); break;

        case WASM_OP_F32_EQ: fputs("f32.eq\n", out); break;
        case WASM_OP_F32_NE: fputs("f32.ne\n", out); break;
        case WASM_OP_F32_LT: fputs("f32.lt\n", out); break;
        case WASM_OP_F32_GT: fputs("f32.gt\n", out); break;
        case WASM_OP_F32_LE: fputs("f32.le\n", out); break;
        case WASM_OP_F32_GE: fputs("f32.ge\n", out); break;

        case WASM_OP_F64_EQ: fputs("f64.eq\n", out); break;
        case WASM_OP_F64_NE: fputs("f64.ne\n", out); break;
        case WASM_OP_F64_LT: fputs("f64.lt\n", out); break;
        case WASM_OP_F64_GT: fputs("f64.gt\n", out); break;
        case WASM_OP_F64_LE: fputs("f64.le\n", out); break;
        case WASM_OP_F64_GE: fputs("f64.ge\n", out); break;

        case WASM_OP_I32_CLZ:    fputs("i32.clz\n", out); break;
        case WASM_OP_I32_CTZ:    fputs("i32.ctz\n", out); break;
        case WASM_OP_I32_POPCNT: fputs("i32.popcnt\n", out); break;
        case WASM_OP_I32_ADD:    fputs("i32.add\n", out); break;
        case WASM_OP_I32_SUB:    fputs("i32.sub\n", out); break;
        case WASM_OP_I32_MUL:    fputs("i32.mul\n", out); break;
        case WASM_OP_I32_DIV_S:  fputs("i32.div_s\n", out); break;
        case WASM_OP_I32_DIV_U:  fputs("i32.div_u\n", out); break;
        case WASM_OP_I32_REM_S:  fputs("i32.rem_s\n", out); break;
        case WASM_OP_I32_REM_U:  fputs("i32.rem_u\n", out); break;
        case WASM_OP_I32_AND:    fputs("i32.and\n", out); break;
        case WASM_OP_I32_OR:     fputs("i32.or\n", out); break;
        case WASM_OP_I32_XOR:    fputs("i32.xor\n", out); break;
        case WASM_OP_I32_SHL:    fputs("i32.shl\n", out); break;
        case WASM_OP_I32_SHR_S:  fputs("i32.shr_s\n", out); break;
        case WASM_OP_I32_SHR_U:  fputs("i32.shr_u\n", out); break;
        case WASM_OP_I32_ROTL:   fputs("i32.rotl\n", out); break;
        case WASM_OP_I32_ROTR:   fputs("i32.rotr\n", out); break;

        case WASM_OP_I64_CLZ:    fputs("i64.clz\n", out); break;
        case WASM_OP_I64_CTZ:    fputs("i64.ctz\n", out); break;
        case WASM_OP_I64_POPCNT: fputs("i64.popcnt\n", out); break;
        case WASM_OP_I64_ADD:    fputs("i64.add\n", out); break;
        case WASM_OP_I64_SUB:    fputs("i64.sub\n", out); break;
        case WASM_OP_I64_MUL:    fputs("i64.mul\n", out); break;
        case WASM_OP_I64_DIV_S:  fputs("i64.div_s\n", out); break;
        case WASM_OP_I64_DIV_U:  fputs("i64.div_u\n", out); break;
        case WASM_OP_I64_REM_S:  fputs("i64.rem_s\n", out); break;
        case WASM_OP_I64_REM_U:  fputs("i64.rem_u\n", out); break;
        case WASM_OP_I64_AND:    fputs("i64.and\n", out); break;
        case WASM_OP_I64_OR:     fputs("i64.or\n", out); break;
        case WASM_OP_I64_XOR:    fputs("i64.xor\n", out); break;
        case WASM_OP_I64_SHL:    fputs("i64.shl\n", out); break;
        case WASM_OP_I64_SHR_S:  fputs("i64.shr_s\n", out); break;
        case WASM_OP_I64_SHR_U:  fputs("i64.shr_u\n", out); break;
        case WASM_OP_I64_ROTL:   fputs("i64.rotl\n", out); break;
        case WASM_OP_I64_ROTR:   fputs("i64.rotr\n", out); break;

        case WASM_OP_F32_ABS:      fputs("f32.abs\n", out); break;
        case WASM_OP_F32_NEG:      fputs("f32.neg\n", out); break;
        case WASM_OP_F32_CEIL:     fputs("f32.ceil\n", out); break;
        case WASM_OP_F32_FLOOR:    fputs("f32.floor\n", out); break;
        case WASM_OP_F32_TRUNC:    fputs("f32.trunc\n", out); break;
        case WASM_OP_F32_NEAREST:  fputs("f32.nearest\n", out); break;
        case WASM_OP_F32_SQRT:     fputs("f32.sqrt\n", out); break;
        case WASM_OP_F32_ADD:      fputs("f32.add\n", out); break;
        case WASM_OP_F32_SUB:      fputs("f32.sub\n", out); break;
        case WASM_OP_F32_MUL:      fputs("f32.mul\n", out); break;
        case WASM_OP_F32_DIV:      fputs("f32.div\n", out); break;
        case WASM_OP_F32_MIN:      fputs("f32.min\n", out); break;
        case WASM_OP_F32_MAX:      fputs("f32.max\n", out); break;
        case WASM_OP_F32_COPYSIGN: fputs("f32.copysign\n", out); break;

        case WASM_OP_F64_ABS:      fputs("f64.abs\n", out); break;
        case WASM_OP_F64_NEG:      fputs("f64.neg\n", out); break;
        case WASM_OP_F64_CEIL:     fputs("f64.ceil\n", out); break;
        case WASM_OP_F64_FLOOR:    fputs("f64.floor\n", out); break;
        case WASM_OP_F64_TRUNC:    fputs("f64.trunc\n", out); break;
        case WASM_OP_F64_NEAREST:  fputs("f64.nearest\n", out); break;
        case WASM_OP_F64_SQRT:     fputs("f64.sqrt\n", out); break;
        case WASM_OP_F64_ADD:      fputs("f64.add\n", out); break;
        case WASM_OP_F64_SUB:      fputs("f64.sub\n", out); break;
        case WASM_OP_F64_MUL:      fputs("f64.mul\n", out); break;
        case WASM_OP_F64_DIV:      fputs("f64.div\n", out); break;
        case WASM_OP_F64_MIN:      fputs("f64.min\n", out); break;
        case WASM_OP_F64_MAX:      fputs("f64.max\n", out); break;
        case WASM_OP_F64_COPYSIGN: fputs("f64.copysign\n", out); break;

        case WASM_OP_I32_WRAP_I64:        fputs("i32.wrap_i64\n", out); break;
        case WASM_OP_I32_TRUNC_F32_S:     fputs("i32.trunc_f32_s\n", out); break;
        case WASM_OP_I32_TRUNC_F32_U:     fputs("i32.trunc_f32_u\n", out); break;
        case WASM_OP_I32_TRUNC_F64_S:     fputs("i32.trunc_f64_s\n", out); break;
        case WASM_OP_I32_TRUNC_F64_U:     fputs("i32.trunc_f64_u\n", out); break;
        case WASM_OP_I64_EXTEND_I32_S:    fputs("i64.extend_i32_s\n", out); break;
        case WASM_OP_I64_EXTEND_I32_U:    fputs("i64.extend_i32_u\n", out); break;
        case WASM_OP_I64_TRUNC_F32_S:     fputs("i64.trunc_f32_s\n", out); break;
        case WASM_OP_I64_TRUNC_F32_U:     fputs("i64.trunc_f32_u\n", out); break;
        case WASM_OP_I64_TRUNC_F64_S:     fputs("i64.trunc_f64_s\n", out); break;
        case WASM_OP_I64_TRUNC_F64_U:     fputs("i64.trunc_f64_u\n", out); break;
        case WASM_OP_F32_CONVERT_I32_S:   fputs("f32.convert_i32_s\n", out); break;
        case WASM_OP_F32_CONVERT_I32_U:   fputs("f32.convert_i32_u\n", out); break;
        case WASM_OP_F32_CONVERT_I64_S:   fputs("f32.convert_i64_s\n", out); break;
        case WASM_OP_F32_CONVERT_I64_U:   fputs("f32.convert_i64_u\n", out); break;
        case WASM_OP_F32_DEMOTE_F64:      fputs("f32.demote_f64\n", out); break;
        case WASM_OP_F64_CONVERT_I32_S:   fputs("f64.convert_i32_s\n", out); break;
        case WASM_OP_F64_CONVERT_I32_U:   fputs("f64.convert_i32_u\n", out); break;
        case WASM_OP_F64_CONVERT_I64_S:   fputs("f64.convert_i64_s\n", out); break;
        case WASM_OP_F64_CONVERT_I64_U:   fputs("f64.convert_i64_u\n", out); break;
        case WASM_OP_F64_PROMOTE_F32:     fputs("f64.promote_f32\n", out); break;
        case WASM_OP_I32_REINTERPRET_F32: fputs("i32.reinterpret_f32\n", out); break;
        case WASM_OP_I64_REINTERPRET_F64: fputs("i64.reinterpret_f64\n", out); break;
        case WASM_OP_F32_REINTERPRET_I32: fputs("f32.reinterpret_i32\n", out); break;
        case WASM_OP_F64_REINTERPRET_I64: fputs("f64.reinterpret_i64\n", out); break;

        case WASM_OP_I32_TRUNC_SAT_F32_S: fputs("i32.trunc_sat_f32_s\n", out); break;
        case WASM_OP_I32_TRUNC_SAT_F32_U: fputs("i32.trunc_sat_f32_u\n", out); break;
        case WASM_OP_I32_TRUNC_SAT_F64_S: fputs("i32.trunc_sat_f64_s\n", out); break;
        case WASM_OP_I32_TRUNC_SAT_F64_U: fputs("i32.trunc_sat_f64_u\n", out); break;
        case WASM_OP_I64_TRUNC_SAT_F32_S: fputs("i64.trunc_sat_f32_s\n", out); break;
        case WASM_OP_I64_TRUNC_SAT_F32_U: fputs("i64.trunc_sat_f32_u\n", out); break;
        case WASM_OP_I64_TRUNC_SAT_F64_S: fputs("i64.trunc_sat_f64_s\n", out); break;
        case WASM_OP_I64_TRUNC_SAT_F64_U: fputs("i64.trunc_sat_f64_u\n", out); break;
    }
}

bool pir_wasm_write_wat(const WasmModule *wm, FILE *out) {
    fputs("(module\n", out);

    /* Types */
    for (uint32_t i = 0u; i < wm->type_count; ++i) {
        const WasmTypeSig *t = &wm->types[i];
        fprintf(out, "  (type (;%" PRIu32 ";) (func", i);
        if (t->param_count > 0u) {
            fputs(" (param", out);
            for (uint32_t k = 0u; k < t->param_count; ++k) {
                fprintf(out, " %s", valtype_str(t->params[k]));
            }
            fputc(')', out);
        }
        if (t->has_result) {
            fprintf(out, " (result %s)", valtype_str(t->result));
        }
        fputs("))\n", out);
    }

    /* Imports */
    for (uint32_t i = 0u; i < wm->import_count; ++i) {
        const WasmImportFunc *imp = &wm->imports[i];
        fputs("  (import ", out);
        wat_write_str(out, imp->mod_name);
        fputc(' ', out);
        wat_write_str(out, imp->field_name);
        fprintf(out, " (func (;%" PRIu32 ";) (type %" PRIu32 ")))\n", imp->func_idx, imp->type_idx);
    }
    for (uint32_t i = 0u; i < wm->import_global_count; ++i) {
        const WasmImportGlobal *ig = &wm->import_globals[i];
        fputs("  (import ", out);
        wat_write_str(out, ig->mod_name);
        fputc(' ', out);
        wat_write_str(out, ig->field_name);
        if (ig->is_mutable) {
            fprintf(out, " (global (;%" PRIu32 ";) (mut %s)))\n",
                    ig->global_idx, valtype_str(ig->val_type));
        } else {
            fprintf(out, " (global (;%" PRIu32 ";) %s))\n",
                    ig->global_idx, valtype_str(ig->val_type));
        }
    }

    /* Indirect call table */
    if (wm->table_func_count > 0u || wm->has_indirect_call) {
        fprintf(out, "  (table (;0;) %" PRIu32 " funcref)\n", 1u + wm->table_func_count);
    }

    /* Linear memory */
    if (wm->is_mem64) {
        fprintf(out, "  (memory (;0;) i64 %" PRIu64 ")\n", wm->init_mem_pages);
    } else {
        fprintf(out, "  (memory (;0;) %" PRIu64 ")\n", wm->init_mem_pages);
    }

    /* Defined globals ($__stack_pointer, $__heap_ptr, and exported data addresses) */
    for (uint32_t i = 0u; i < wm->global_count; ++i) {
        const WasmGlobalDef *gd = &wm->globals[i];
        fprintf(out, "  (global (;%" PRIu32 " ", gd->global_idx);
        wat_write_comment_name(out, gd->name);
        if (gd->is_mutable) {
            fprintf(out, ";) (mut %s) ", valtype_str(gd->val_type));
        } else {
            fprintf(out, ";) %s ", valtype_str(gd->val_type));
        }
        if (gd->val_type == WASM_VAL_I64) {
            fprintf(out, "(i64.const %" PRId64 "))\n", gd->init_val);
        } else {
            fprintf(out, "(i32.const %" PRId32 "))\n", (int32_t)gd->init_val);
        }
    }

    /* Exports */
    for (uint32_t i = 0u; i < wm->export_count; ++i) {
        const WasmExport *ex = &wm->exports[i];
        fputs("  (export ", out);
        wat_write_str(out, ex->name);
        switch (ex->kind) {
            case WASM_EXPORT_FUNC:   fprintf(out, " (func %" PRIu32 "))\n", ex->index); break;
            case WASM_EXPORT_TABLE:  fprintf(out, " (table %" PRIu32 "))\n", ex->index); break;
            case WASM_EXPORT_MEMORY: fprintf(out, " (memory %" PRIu32 "))\n", ex->index); break;
            case WASM_EXPORT_GLOBAL: fprintf(out, " (global %" PRIu32 "))\n", ex->index); break;
        }
    }

    /* Element segment for indirect call table (starting at slot 1) */
    if (wm->table_func_count > 0u) {
        fputs("  (elem (;0;) (i32.const 1) func", out);
        for (uint32_t i = 0u; i < wm->table_func_count; ++i) {
            fprintf(out, " %" PRIu32, wm->table_funcs[i]);
        }
        fputs(")\n", out);
    }

    /* Defined functions */
    for (uint32_t i = 0u; i < wm->func_count; ++i) {
        const WasmFuncDef *wf = &wm->funcs[i];
        const WasmTypeSig *t  = &wm->types[wf->type_idx];
        fprintf(out, "  (func (;%" PRIu32 " ", wf->func_idx);
        wat_write_comment_name(out, wf->name);
        fprintf(out, ";) (type %" PRIu32 ")", wf->type_idx);
        if (t->param_count > 0u) {
            fputs(" (param", out);
            for (uint32_t k = 0u; k < t->param_count; ++k) {
                fprintf(out, " %s", valtype_str(t->params[k]));
            }
            fputc(')', out);
        }
        if (t->has_result) {
            fprintf(out, " (result %s)", valtype_str(t->result));
        }
        fputc('\n', out);
        if (wf->local_count > 0u) {
            fputs("    (local", out);
            for (uint32_t k = 0u; k < wf->local_count; ++k) {
                fprintf(out, " %s", valtype_str(wf->locals[k]));
            }
            fputs(")\n", out);
        }
        uint32_t indent = 2u;
        for (uint32_t k = 0u; k < wf->inst_count; ++k) {
            wat_write_inst(out, &wf->insts[k], &indent);
        }
        fputs("  )\n", out);
    }

    /* Active data segments */
    for (uint32_t i = 0u; i < wm->data_seg_count; ++i) {
        const WasmDataSeg *seg = &wm->data_segs[i];
        if (wm->is_mem64) {
            fprintf(out, "  (data (;%" PRIu32 ";) (i64.const %" PRIu64 ") ", i, seg->mem_offset);
        } else {
            fprintf(out, "  (data (;%" PRIu32 ";) (i32.const %" PRIu64 ") ", i, seg->mem_offset);
        }
        wat_write_bytes(out, seg->bytes, seg->len);
        fputs(")\n", out);
    }

    fputs(")\n", out);
    return ferror(out) == 0;
}

bool pir_wasm_emit_wat(const PirModule *mod, const PirTargetSpec *target,
                       FILE *out, PirDiag *diag) {
    WasmModule wm;
    if (!pir_wasm_lower_module(mod, target, &wm, diag)) return false;
    bool ok = pir_wasm_write_wat(&wm, out);
    wasm_module_destroy(&wm);
    return ok;
}
