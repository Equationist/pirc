/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pir_writer.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static void
pir_buf_reserve(struct pir_buf *b, size_t extra)
{
	if (b->len + extra + 1 <= b->cap) {
		return;
	}
	size_t ncap = b->cap ? b->cap * 2 : 4096;
	while (ncap < b->len + extra + 1) {
		ncap *= 2;
	}
	char *nd = realloc(b->data, ncap);
	if (!nd) {
		fprintf(stderr, "hare-pir: out of memory\n");
		abort();
	}
	b->data = nd;
	b->cap = ncap;
}

void
pir_buf_init(struct pir_buf *b)
{
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
}

void
pir_buf_free(struct pir_buf *b)
{
	free(b->data);
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
}

void
pir_buf_putc(struct pir_buf *b, char c)
{
	pir_buf_reserve(b, 1);
	b->data[b->len++] = c;
	b->data[b->len] = '\0';
}

void
pir_buf_putn(struct pir_buf *b, const char *s, size_t n)
{
	if (n == 0) {
		return;
	}
	pir_buf_reserve(b, n);
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

void
pir_buf_puts(struct pir_buf *b, const char *s)
{
	if (!s) {
		return;
	}
	pir_buf_putn(b, s, strlen(s));
}

void
pir_buf_printf(struct pir_buf *b, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int needed = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (needed < 0) {
		return;
	}
	pir_buf_reserve(b, (size_t)needed);
	va_start(ap, fmt);
	vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, ap);
	va_end(ap);
	b->len += (size_t)needed;
}

static bool
is_pir_bare_ident(const char *s)
{
	if (!s || !s[0]) {
		return false;
	}
	unsigned char c0 = (unsigned char)s[0];
	if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
		return false;
	}
	for (const char *p = s + 1; *p; ++p) {
		unsigned char c = (unsigned char)*p;
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		      (c >= '0' && c <= '9') || c == '_')) {
			return false;
		}
	}
	return true;
}

void
pir_buf_sym(struct pir_buf *b, const char *name)
{
	pir_buf_putc(b, '@');
	if (is_pir_bare_ident(name)) {
		pir_buf_puts(b, name);
	} else {
		pir_buf_quoted_str(b, name ? name : "");
	}
}

static void
pir_buf_sanitized(struct pir_buf *b, const char *s)
{
	for (const char *p = s; p && *p; ++p) {
		unsigned char c = (unsigned char)*p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || c == '_') {
			pir_buf_putc(b, (char)c);
		} else {
			pir_buf_putc(b, '_');
		}
	}
}

void
pir_buf_type_sym(struct pir_buf *b, const char *qbe_type_name)
{
	pir_buf_puts(b, "@__ht_");
	pir_buf_sanitized(b, qbe_type_name);
}

void
pir_buf_local(struct pir_buf *b, const char *name)
{
	pir_buf_puts(b, "%v_");
	pir_buf_sanitized(b, name);
}

void
pir_buf_label(struct pir_buf *b, const char *name)
{
	pir_buf_puts(b, ".L_");
	pir_buf_sanitized(b, name);
}

void
pir_buf_quoted_bytes(struct pir_buf *b, const char *bytes, size_t len)
{
	pir_buf_putc(b, '"');
	for (size_t i = 0; i < len; ++i) {
		unsigned char c = (unsigned char)bytes[i];
		switch (c) {
		case '\\': pir_buf_puts(b, "\\\\"); break;
		case '"':  pir_buf_puts(b, "\\\""); break;
		case '\n': pir_buf_puts(b, "\\n"); break;
		case '\r': pir_buf_puts(b, "\\r"); break;
		case '\t': pir_buf_puts(b, "\\t"); break;
		default:
			if (c >= 0x20 && c < 0x7f) {
				pir_buf_putc(b, (char)c);
			} else {
				pir_buf_printf(b, "\\x%02x", (unsigned)c);
			}
			break;
		}
	}
	pir_buf_putc(b, '"');
}

void
pir_buf_quoted_str(struct pir_buf *b, const char *s)
{
	pir_buf_quoted_bytes(b, s, strlen(s));
}
