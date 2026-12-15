/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef HARE_GEN_PIR_H
#define HARE_GEN_PIR_H

#include <stdbool.h>
#include <stdio.h>

#include "check.h"
#include "identifier.h"

struct gen_pir_options {
	const char *target_triple; /* e.g. "aarch64-apple-darwin" */
	bool emit_debug_locs;      /* -g: emit PIR .file/.loc/.dbg_* debug metadata */
	bool wrap_main;            /* wrap Hare `export fn main() void` in C `int main()` */
	bool interp_mode;          /* invoke @init/@fini inside @main wrapper for pirc --interp */
};

/*
 * Generate a complete PIR v1.0.0 HIR module directly from upstream harec's
 * type-checked `struct unit` AST (zero QBE dependency).
 */
void gen_pir(const struct unit *unit,
             struct intern_table *itbl,
             const struct gen_pir_options *opts,
             FILE *out);

#endif
