/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef HARE_PIR_WRITER_H
#define HARE_PIR_WRITER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Growable text buffer for constructing PIR v1.0.0 HIR modules. */
struct pir_buf {
	char *data;
	size_t len;
	size_t cap;
};

void pir_buf_init(struct pir_buf *b);
void pir_buf_free(struct pir_buf *b);
void pir_buf_putc(struct pir_buf *b, char c);
void pir_buf_puts(struct pir_buf *b, const char *s);
void pir_buf_putn(struct pir_buf *b, const char *s, size_t n);
void pir_buf_printf(struct pir_buf *b, const char *fmt, ...);

/* Emit a PIR @symbol (quoting as @"..." if needed). */
void pir_buf_sym(struct pir_buf *b, const char *name);

/* Emit a sanitized PIR aggregate type symbol: @__ht_<sanitized>. */
void pir_buf_type_sym(struct pir_buf *b, const char *qbe_type_name);

/* Emit a sanitized PIR local identifier: %<sanitized>. */
void pir_buf_local(struct pir_buf *b, const char *name);

/* Emit a sanitized PIR block label: .<sanitized>. */
void pir_buf_label(struct pir_buf *b, const char *name);

/* Emit a double-quoted PIR string literal with full byte escaping. */
void pir_buf_quoted_bytes(struct pir_buf *b, const char *bytes, size_t len);
void pir_buf_quoted_str(struct pir_buf *b, const char *s);

#endif
