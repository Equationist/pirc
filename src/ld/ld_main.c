/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Standalone entry point for `pirld` (PIR Universal Linker).
 */

#include "ld/ld.h"

int main(int argc, char **argv) {
    return pir_ld_main_argv(argc, argv);
}
