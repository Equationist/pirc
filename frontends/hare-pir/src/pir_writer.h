/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef HARE_PIR_WRITER_H
#define HARE_PIR_WRITER_H

#include "../../common/pir_bridge_common.h"

/* Alias PirCommonBuf for hare-pir's `struct pir_buf` usage. */
#define pir_buf PirCommonBuf

void pir_buf_init(struct pir_buf *b);
void pir_buf_free(struct pir_buf *b);
void pir_buf_putc(struct pir_buf *b, char c);
void pir_buf_puts(struct pir_buf *b, const char *s);
void pir_buf_putn(struct pir_buf *b, const char *s, size_t n);
void pir_buf_printf(struct pir_buf *b, const char *fmt, ...);

/* Emit a PIR @symbol (quoting as @"..." if needed; empty -> @_anon). */
void pir_buf_sym(struct pir_buf *b, const char *name);

/* Emit a double-quoted PIR string literal with full byte escaping. */
void pir_buf_quoted_bytes(struct pir_buf *b, const char *bytes, size_t len);
void pir_buf_quoted_str(struct pir_buf *b, const char *s);

#endif
