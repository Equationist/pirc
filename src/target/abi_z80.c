/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/* Zilog Z80 (z80-unknown-elf) C ABI Classifier — delegates to shared 16-bit MCU ABI. */

#include "target/abi.h"

bool pir_abi_z80_param(const PirModule *mod, const PirTargetSpec *target,
                       const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    return pir_abi_mcu16_param(mod, target, pd, st, out);
}

bool pir_abi_z80_retbuf(const PirModule *mod, const PirTargetSpec *target,
                        PirType agg_ty, PirAbiArgInfo *out) {
    return pir_abi_mcu16_retbuf(mod, target, agg_ty, out);
}
