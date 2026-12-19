/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_IR_PRINTER_H
#define PIR_IR_PRINTER_H

#include <stdio.h>

#include "ir/ir.h"

void pir_print_module(const PirModule *mod, FILE *out);

#endif /* PIR_IR_PRINTER_H */
