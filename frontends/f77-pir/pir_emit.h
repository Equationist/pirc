/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pir_emit.h -- PIR v1.0.0 HIR backend interface for f77-pir (adapted from f2c).
 */

#ifndef F77_PIR_EMIT_H
#define F77_PIR_EMIT_H

/* Assumes defs.h has already been included */

/* CLI options for PIR emission */
extern char *pir_target_triple;
extern char *pir_output_path;
extern int pir_use_noalias;
extern int pir_fast_fp;
extern const char *pir_argv0;

/* Target info probing (queries pirc --print-target-info; never host sizeof(void*)) */
void pir_init_target_info Argdcl((void));
void pir_sync_target_typesizes Argdcl((void));
int pir_ptr_size Argdcl((void));
int pir_ptr_align Argdcl((void));
int pir_block_align Argdcl((void));
int pir_target_default_forcedouble Argdcl((void));

/* Intermediate declaration file (collects per-proc private globals) */
extern FILE *pir_decls_file;
extern char *pir_decls_fname;

/* Current procedure sequence counter for unique module-private symbol names */
extern int pir_proc_seq;

/* Helper predicates needed by Pass 1 (expr.c, p1output.c, put.c, vax.c) */
int is_unary_op Argdcl((unsigned int));
int is_binary_op Argdcl((unsigned int));
char *dtos Argdcl((double));
void out_init Argdcl((void));

/* Module-level PIR emission hooks called from main.c */
void pir_emit_module_header Argdcl((FILE *));
void pir_emit_commons Argdcl((FILE *));
void pir_emit_literals Argdcl((FILE *));
void pir_emit_externs Argdcl((FILE *));
void pir_emit_main_alias Argdcl((FILE *, const char *));

/* Procedure-level PIR emission (replaces format.c:start_formatting) */
void start_formatting Argdcl((void));

/* Prolog hooks called from proc.c / vax.c */
void pir_prolog_stmt Argdcl((expptr));
void pir_prolog_if_begin Argdcl((Namep));
void pir_prolog_if_end Argdcl((void));
void pir_emit_entry_switch Argdcl((void));
void pir_emit_entry_wrappers Argdcl((FILE *));

/* Static DATA initialization (replaces formatdata.c) */
void pir_emit_init_data Argdcl((FILE **, char *, FILE *, int));

/* Utilities shared between pir_emit.c and pir_data.c */
const char *pir_scalar_ty Argdcl((int));
const char *pir_ftnlen_ty Argdcl((void));
const char *pir_ret_ty Argdcl((int, int));
int pir_type_align Argdcl((int));
long pir_var_byte_size Argdcl((Namep));
void pir_emit_escaped_bytes Argdcl((FILE *, const char *, long));
void pir_emit_int_data_item Argdcl((FILE *, int, long long));
void pir_emit_float_lit Argdcl((FILE *, int, const char *, double));
void pir_mark_global_emitted Argdcl((const char *));
int pir_is_global_emitted Argdcl((const char *));
void pir_format_proc_sym Argdcl((char *, size_t, const char *));

#endif /* F77_PIR_EMIT_H */
