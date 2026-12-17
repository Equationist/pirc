/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef P5_TO_PIR_H
#define P5_TO_PIR_H

#include <stdbool.h>

/*
 * Lower a Pascal-P5 intermediate file (in_path) to PIR v1.0.0 HIR (out_path,
 * or stdout if out_path is NULL).
 * Returns 0 on success, non-zero on error.
 */
int p5_lower_file(const char *in_path, const char *out_path,
                  const char *target, bool checks);

#endif /* P5_TO_PIR_H */
