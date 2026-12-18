/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_writer.h"

void
pir_buf_init(struct pir_buf *b)
{
	pir_cbuf_init(b);
}

void
pir_buf_free(struct pir_buf *b)
{
	pir_cbuf_free(b);
}

void
pir_buf_putc(struct pir_buf *b, char c)
{
	pir_cbuf_putc(b, c);
}

void
pir_buf_putn(struct pir_buf *b, const char *s, size_t n)
{
	pir_cbuf_putn(b, s, n);
}

void
pir_buf_puts(struct pir_buf *b, const char *s)
{
	pir_cbuf_puts(b, s);
}

void
pir_buf_printf(struct pir_buf *b, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	pir_cbuf_vprintf(b, fmt, ap);
	va_end(ap);
}

void
pir_buf_sym(struct pir_buf *b, const char *name)
{
	pir_cbuf_emit_sym(b, name);
}

void
pir_buf_quoted_bytes(struct pir_buf *b, const char *bytes, size_t len)
{
	pir_cbuf_emit_quoted_bytes(b, bytes, len);
}

void
pir_buf_quoted_str(struct pir_buf *b, const char *s)
{
	pir_cbuf_emit_quoted_str(b, s);
}
