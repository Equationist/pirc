/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) Frame Lowering.
 * Delegates to the shared SPARCv8/SPARCv9 register-window frame lowerer.
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

bool pir_sparc64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    return pir_frame_lower_sparc(mf, true);
}
