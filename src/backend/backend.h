/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_BACKEND_H
#define PIR_BACKEND_BACKEND_H

#include <stdbool.h>
#include <stdio.h>

#include "backend/mir.h"
#include "common/diag.h"
#include "ir/ir.h"
#include "obj/obj.h"

/* =========================================================================
 * CodeEmitter Vtable (Shared between Phase 1 ASM and M9 Direct Obj Emitters)
 * ========================================================================= */

typedef struct PirCodeEmitter PirCodeEmitter;

struct PirCodeEmitter {
    void *ctx;
    bool (*emit_module_header)(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target);
    bool (*emit_function)(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf);
    bool (*emit_globals)(PirCodeEmitter *em, const PirModule *mod,
                         const PirTargetSpec *target);
    bool (*emit_module_footer)(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target);
};

/* Register allocation (target-configured linear scan + parallel copy sequentializer) */
bool pir_regalloc_run(MFunc *mf, PirDiag *diag);

/* Optional post-RA intra-block latency list scheduler for in-order RISC cores */
void pir_sched_run(MFunc *mf);

#ifdef PIR_VERIFY_ALL
/* MIR structural verifiers (pre-regalloc and post-regalloc) */
bool pir_mir_verify_pre_ra(const MFunc *mf, PirDiag *diag);
bool pir_mir_verify_post_ra(const MFunc *mf, PirDiag *diag);
#endif

/* ARM64 backend passes (M6) */
bool pir_arm64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_arm64_frame_lower(MFunc *mf, PirDiag *diag);
void pir_arm64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_arm64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* x86-64 backend passes (M8) */
static inline bool pir_x64_use_vex(const PirTargetSpec *target) {
    return target && (target->caps.max_simd_bits >= 256u || target->caps.has_hw_fma);
}
bool pir_x64_can_omit_fp(const MFunc *mf);
bool pir_x64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_x64_frame_lower(MFunc *mf, PirDiag *diag);
void pir_x64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_x64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* RISC-V 32-bit (RV32IMAFD) backend passes */
bool pir_rv32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_rv32_frame_lower(MFunc *mf, PirDiag *diag);
void pir_rv32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_rv32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* RISC-V 64-bit (RV64IMAFD) backend passes */
bool pir_rv64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_rv64_frame_lower(MFunc *mf, PirDiag *diag);
void pir_rv64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_rv64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* PowerPC 32-bit Big-Endian (SysV SVR4) backend passes */
bool pir_ppc32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_ppc32_frame_lower(MFunc *mf, PirDiag *diag);
void pir_ppc32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_ppc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* PowerPC 64-bit Little-Endian (ELFv2 / POWER8) backend passes */
bool pir_ppc64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_ppc64_frame_lower(MFunc *mf, PirDiag *diag);
void pir_ppc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_ppc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* AVR 8-bit / 16-bit-pair (ATmega1280) backend passes */
bool pir_avr_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_avr_frame_lower(MFunc *mf, PirDiag *diag);
void pir_avr_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_avr_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* TI MSP430 (16-bit Von Neumann, msp430-unknown-elf) backend passes */
bool pir_msp430_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_msp430_frame_lower(MFunc *mf, PirDiag *diag);
void pir_msp430_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_msp430_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Motorola 68000 / 68040 (big-endian, FPU %fp0..%fp7) backend passes */
bool pir_m68k_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_m68k_frame_lower(MFunc *mf, PirDiag *diag);
void pir_m68k_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_m68k_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* SPARC 32-bit Big-Endian (SPARCv8, register windows + FPU %f0..%f31) backend passes */
bool pir_sparc32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_sparc32_frame_lower(MFunc *mf, PirDiag *diag);
void pir_sparc32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_sparc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* SPARC 64-bit Big-Endian (SPARCv9, +2047 stack bias, register windows + FPU) backend passes */
bool pir_sparc64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_sparc64_frame_lower(MFunc *mf, PirDiag *diag);
void pir_sparc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_sparc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* MIPS 32-bit (MIPS32r2 BE/LE, O32 ABI, CP1 FPU) backend passes */
bool pir_mips32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_mips32_frame_lower(MFunc *mf, PirDiag *diag);
void pir_mips32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_mips32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* MIPS 64-bit (MIPS64r2 BE/LE, N64 ABI, 64-bit CP1 FPU) backend passes */
bool pir_mips64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_mips64_frame_lower(MFunc *mf, PirDiag *diag);
void pir_mips64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_mips64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* IBM s390x (SystemZ z13, 64-bit Big-Endian, ELF ABI) backend passes */
bool pir_s390x_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_s390x_frame_lower(MFunc *mf, PirDiag *diag);
void pir_s390x_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_s390x_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* LoongArch64 (LP64D, 64-bit Little-Endian) backend emitter (shares rv64 isel/frame) */
void pir_loongarch64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_loongarch64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16) & ARM32 (ARMv7-A VFPv3-D16) backend passes */
bool pir_thumb2_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_thumb2_frame_lower(MFunc *mf, PirDiag *diag);
void pir_thumb2_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_thumb2_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1, soft-float, 16-bit ISA) emitter */
void pir_thumb1_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_thumb1_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);
void pir_arm32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_arm32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* x86 32-bit (i386 / SysV cdecl + SSE2 scalar FP) backend passes */
bool pir_i386_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_i386_frame_lower(MFunc *mf, PirDiag *diag);
void pir_i386_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_i386_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Xtensa (32-bit Little-Endian, Call0 ABI, soft-float) backend passes */
bool pir_xtensa_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_xtensa_frame_lower(MFunc *mf, PirDiag *diag);
void pir_xtensa_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_xtensa_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Microchip PIC18 & PIC16 Enhanced Mid-Range (16-bit pair, Harvard) backend passes */
bool pir_pic_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_pic_frame_lower(MFunc *mf, PirDiag *diag);
void pir_pic18_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_pic18_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);
void pir_pic16_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_pic16_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Intel 8051 / MCS-51 (16-bit pair ABI over IRAM + XDATA) backend passes */
bool pir_i8051_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_i8051_frame_lower(MFunc *mf, PirDiag *diag);
void pir_i8051_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_i8051_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Zilog Z80 (16-bit pair ABI: DE/BC/IX/SP + direct-RAM register file) backend passes */
bool pir_z80_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_z80_frame_lower(MFunc *mf, PirDiag *diag);
void pir_z80_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_z80_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* MOS 6502 / WDC 65C02 / WDC 65816 (16-bit Zero Page register-pair ABI) backend passes */
bool pir_mos65_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_mos65_frame_lower(MFunc *mf, PirDiag *diag);
void pir_mos6502_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_mos6502_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);
void pir_mos65816_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_mos65816_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* STMicroelectronics STM8 (16-bit Big-Endian, Zero-Page pair ABI) backend passes */
bool pir_stm8_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_stm8_frame_lower(MFunc *mf, PirDiag *diag);
void pir_stm8_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_stm8_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Intel 8086 Real Mode (16-bit Little-Endian CISC) backend passes */
bool pir_i8086_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_i8086_frame_lower(MFunc *mf, PirDiag *diag);
void pir_i8086_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_i8086_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Microchip PIC24 / dsPIC (16-bit Modified Harvard RISC, W0..W15) backend passes */
bool pir_pic24_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag);
bool pir_pic24_frame_lower(MFunc *mf, PirDiag *diag);
void pir_pic24_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target);
void pir_pic24_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

/* Top-level backend drivers: lower every defined function to post-regalloc MFunc
 * and stream through either the text assembly emitter or direct object emitter. */
bool pir_backend_emit_asm(const PirModule *mod, const PirTargetSpec *target,
                          FILE *out, PirDiag *diag);
bool pir_backend_can_emit_obj_direct(const PirModule *mod, const PirTargetSpec *target);
bool pir_backend_emit_obj(const PirModule *mod, const PirTargetSpec *target,
                          const char *output_path, PirDiag *diag);

#endif /* PIR_BACKEND_BACKEND_H */
