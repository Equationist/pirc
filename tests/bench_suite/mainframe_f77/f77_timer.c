/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable monotonic wall-clock helper callable from Fortran 77:
 *   DOUBLE PRECISION F77CLK
 *   EXTERNAL F77CLK
 */

#include <stdint.h>
#include <time.h>

double f77clk_(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
