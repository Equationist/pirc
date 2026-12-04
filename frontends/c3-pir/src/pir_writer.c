/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pir_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <math.h>

PirBridgeConfig g_pir_bridge = {0};

void pir_buf_init(PirBuf *b)
{
	b->data = NULL;
	b->len  = 0;
	b->cap  = 0;
}

void pir_buf_free(PirBuf *b)
{
	free(b->data);
	b->data = NULL;
	b->len  = 0;
	b->cap  = 0;
}

void pir_buf_clear(PirBuf *b)
{
	b->len = 0;
	if (b->data)
	{
		b->data[0] = '\0';
	}
}

void pir_buf_reserve(PirBuf *b, size_t extra)
{
	size_t need = b->len + extra + 1;
	if (need <= b->cap) return;
	size_t new_cap = b->cap ? b->cap * 2 : 1024;
	while (new_cap < need) new_cap *= 2;
	char *p = (char *)realloc(b->data, new_cap);
	if (!p)
	{
		fprintf(stderr, "c3-pir: out of memory allocating %zu bytes\n", new_cap);
		exit(1);
	}
	b->data = p;
	b->cap  = new_cap;
}

void pir_buf_append_n(PirBuf *b, const char *s, size_t n)
{
	if (!s || n == 0) return;
	pir_buf_reserve(b, n);
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

void pir_buf_append(PirBuf *b, const char *s)
{
	if (!s) return;
	pir_buf_append_n(b, s, strlen(s));
}

void pir_buf_append_char(PirBuf *b, char ch)
{
	pir_buf_reserve(b, 1);
	b->data[b->len++] = ch;
	b->data[b->len]   = '\0';
}

void pir_buf_vprintf(PirBuf *b, const char *fmt, va_list ap)
{
	va_list ap2;
	va_copy(ap2, ap);
	int n = vsnprintf(NULL, 0, fmt, ap);
	if (n <= 0)
	{
		va_end(ap2);
		return;
	}
	pir_buf_reserve(b, (size_t)n);
	vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
	b->len += (size_t)n;
	va_end(ap2);
}

void pir_buf_printf(PirBuf *b, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	pir_buf_vprintf(b, fmt, ap);
	va_end(ap);
}

const char *pir_intern(const char *s)
{
	if (!s) return "_anon";
	uint32_t len = (uint32_t)strlen(s);
	TokenType tt = TOKEN_INVALID_TOKEN;
	return symtab_add(s, len, fnv1a(s, len), &tt);
}

const char *pir_sanitize_ident(const char *s)
{
	if (!s || !*s) return "_anon";
	bool clean = ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z') || s[0] == '_');
	for (const char *p = s; clean && *p; p++)
	{
		char c = *p;
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
		{
			clean = false;
		}
	}
	if (clean) return pir_intern(s);

	PirBuf b;
	pir_buf_init(&b);
	if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z') || s[0] == '_'))
	{
		pir_buf_append_char(&b, '_');
	}
	for (const char *p = s; *p; p++)
	{
		char c = *p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
		{
			pir_buf_append_char(&b, c);
		}
		else if (c == '*')
		{
			pir_buf_append_char(&b, 'p');
		}
		else if (c == '.' || c == ':')
		{
			pir_buf_append(&b, "__");
		}
		else
		{
			pir_buf_append_char(&b, '_');
		}
	}
	const char *res = pir_intern(b.data ? b.data : "_anon");
	pir_buf_free(&b);
	return res;
}

static bool is_bare_pir_ident(const char *s)
{
	if (!s || !*s) return false;
	char c0 = s[0];
	if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) return false;
	for (const char *p = s + 1; *p; p++)
	{
		char c = *p;
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
		{
			return false;
		}
	}
	return true;
}

void pir_emit_quoted_bytes(PirBuf *b, const uint8_t *bytes, size_t len)
{
	pir_buf_append_char(b, '"');
	for (size_t i = 0; i < len; i++)
	{
		uint8_t c = bytes[i];
		switch (c)
		{
			case '\\': pir_buf_append(b, "\\\\"); break;
			case '"':  pir_buf_append(b, "\\\""); break;
			case '\n': pir_buf_append(b, "\\n");  break;
			case '\r': pir_buf_append(b, "\\r");  break;
			case '\t': pir_buf_append(b, "\\t");  break;
			case '\0': pir_buf_append(b, "\\0");  break;
			default:
				if (c >= 0x20 && c < 0x7f)
				{
					pir_buf_append_char(b, (char)c);
				}
				else
				{
					pir_buf_printf(b, "\\x%02x", (unsigned)c);
				}
				break;
		}
	}
	pir_buf_append_char(b, '"');
}

void pir_emit_sym(PirBuf *b, const char *sym)
{
	if (!sym || !*sym)
	{
		pir_buf_append(b, "@_anon");
		return;
	}
	if (sym[0] == '\x01')
	{
		pir_buf_append(b, "@raw");
		pir_emit_quoted_bytes(b, (const uint8_t *)(sym + 1), strlen(sym + 1));
		return;
	}
	if (is_bare_pir_ident(sym))
	{
		pir_buf_append_char(b, '@');
		pir_buf_append(b, sym);
	}
	else
	{
		pir_buf_append_char(b, '@');
		pir_emit_quoted_bytes(b, (const uint8_t *)sym, strlen(sym));
	}
}

uint16_t pir_float_to_f16_bits(float f)
{
	uint32_t x;
	memcpy(&x, &f, 4);
	uint32_t sign = (x >> 16) & 0x8000u;
	int32_t exp   = (int32_t)((x >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = x & 0x7fffffu;
	if (((x >> 23) & 0xffu) == 0xffu)
	{
		if (mant != 0) return (uint16_t)(sign | 0x7e00u | (mant >> 13));
		return (uint16_t)(sign | 0x7c00u);
	}
	if (exp <= 0)
	{
		if (exp < -10) return (uint16_t)sign;
		mant |= 0x800000u;
		uint32_t shift = (uint32_t)(14 - exp);
		uint32_t half  = (mant >> shift) + ((mant >> (shift - 1)) & 1u);
		return (uint16_t)(sign | half);
	}
	if (exp >= 31)
	{
		return (uint16_t)(sign | 0x7c00u);
	}
	uint32_t round_bit = (mant >> 12) & 1u;
	uint32_t res = sign | ((uint32_t)exp << 10) | (mant >> 13);
	res += round_bit;
	return (uint16_t)res;
}

uint16_t pir_float_to_bf16_bits(float f)
{
	uint32_t x;
	memcpy(&x, &f, 4);
	if ((x & 0x7fffffffu) > 0x7f800000u)
	{
		/* Quiet NaN */
		return (uint16_t)((x >> 16) | 0x0040u);
	}
	/* Round to nearest even */
	uint32_t lsb = (x >> 16) & 1u;
	return (uint16_t)((x + 0x7fffu + lsb) >> 16);
}

void pir_double_to_f128_bits(double d, uint64_t *out_lo, uint64_t *out_hi)
{
	uint64_t x;
	memcpy(&x, &d, 8);
	uint64_t sign = (x >> 63) & 1ULL;
	uint64_t exp  = (x >> 52) & 0x7ffULL;
	uint64_t frac = x & 0xfffffffffffffULL;

	if (exp == 0)
	{
		if (frac == 0)
		{
			*out_hi = sign << 63;
			*out_lo = 0;
			return;
		}
		/* Normalize subnormal double into normal binary128 */
		int32_t qexp = 16383 - 1022;
		while ((frac & (1ULL << 52)) == 0)
		{
			frac <<= 1;
			qexp--;
		}
		frac &= 0xfffffffffffffULL;
		*out_hi = (sign << 63) | ((uint64_t)qexp << 48) | (frac >> 4);
		*out_lo = (frac & 0xfULL) << 60;
		return;
	}
	if (exp == 0x7ffULL)
	{
		*out_hi = (sign << 63) | (0x7fffULL << 48) | (frac >> 4);
		*out_lo = (frac & 0xfULL) << 60;
		return;
	}
	uint64_t qexp = exp - 1023ULL + 16383ULL;
	*out_hi = (sign << 63) | (qexp << 48) | (frac >> 4);
	*out_lo = (frac & 0xfULL) << 60;
}

void pir_emit_float_bits(PirBuf *b, double val, TypeKind kind)
{
	if (kind == TYPE_F16)
	{
		uint16_t bits = pir_float_to_f16_bits((float)val);
		pir_buf_printf(b, "f16:0x%04x", (unsigned)bits);
	}
	else if (kind == TYPE_BF16)
	{
		uint16_t bits = pir_float_to_bf16_bits((float)val);
		pir_buf_printf(b, "%u", (unsigned)bits);
	}
	else if (kind == TYPE_F32)
	{
		float fv = (float)val;
		uint32_t bits;
		memcpy(&bits, &fv, 4);
		pir_buf_printf(b, "f32:0x%08" PRIx32, bits);
	}
	else
	{
		uint64_t bits;
		memcpy(&bits, &val, 8);
		pir_buf_printf(b, "f64:0x%016" PRIx64, bits);
	}
}

int pir_register_file(PirContext *ctx, FileId file_id)
{
	void *key = (void *)(uintptr_t)(file_id + 1);
	void *val = htable_get(&ctx->file_ids, key);
	if (val) return (int)(uintptr_t)val - 1;

	File *file = source_file_by_id(file_id);
	const char *path = (file && file->full_path && file->full_path[0]) ? file->full_path : "<unknown>";
	int fid = ctx->next_file_id++;
	htable_set(&ctx->file_ids, key, (void *)(uintptr_t)(fid + 1));
	pir_buf_printf(&ctx->files_buf, "file %d ", fid);
	pir_emit_quoted_bytes(&ctx->files_buf, (const uint8_t *)path, strlen(path));
	pir_buf_append_char(&ctx->files_buf, '\n');
	return fid;
}

void pir_emit_loc(PirFunc *f, SourceLocId loc)
{
	if (!f || !f->ctx->emit_debug_loc || !f->block_live || !loc) return;
	SourceLoc *sl = sourcelocptr(loc);
	if (!sl || sl->row == 0) return;
	if (sl->file_id != STDIN_FILE_ID && sl->file_id >= vec_size(compiler.context.loaded_sources)) return;
	int fid  = pir_register_file(f->ctx, sl->file_id);
	int line = (int)sl->row;
	int col  = sl->col > 0 ? (int)sl->col : 1;
	if (fid == f->last_dbg_file && line == f->last_dbg_line && col == f->last_dbg_col) return;
	f->last_dbg_file = fid;
	f->last_dbg_line = line;
	f->last_dbg_col  = col;
	pir_buf_printf(&f->body_buf, "    loc %d, %d, %d\n", fid, line, col);
}

const char *pir_default_host_triple(void)
{
#if defined(__APPLE__) && defined(__aarch64__)
	return "aarch64-apple-darwin";
#elif defined(__APPLE__) && defined(__x86_64__)
	return "x86_64-apple-darwin";
#elif defined(__linux__) && defined(__aarch64__)
	return "aarch64-unknown-linux-gnu";
#elif defined(__linux__) && defined(__x86_64__)
	return "x86_64-unknown-linux-gnu";
#elif defined(__FreeBSD__) && defined(__x86_64__)
	return "x86_64-unknown-freebsd";
#elif defined(__OpenBSD__) && defined(__x86_64__)
	return "x86_64-unknown-openbsd";
#else
	return "x86_64-unknown-linux-gnu";
#endif
}

bool pir_query_target_info(const char *pirc_path, const char *req_triple, PirTargetInfo *out)
{
	memset(out, 0, sizeof(*out));
	out->ptr_bytes   = 8;
	out->ptr_align   = 8;
	out->c_int_bytes = 4;

	int pipefd[2];
	if (pipe(pipefd) != 0) return false;

	pid_t pid = fork();
	if (pid < 0)
	{
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	if (pid == 0)
	{
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		char tgt_flag[256];
		char *argv[4];
		int ac = 0;
		argv[ac++] = (char *)pirc_path;
		if (req_triple && req_triple[0])
		{
			snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", req_triple);
			argv[ac++] = tgt_flag;
		}
		argv[ac++] = "--print-target-info";
		argv[ac] = NULL;
		execvp(pirc_path, argv);
		_exit(127);
	}

	close(pipefd[1]);
	char buf[4096];
	size_t total = 0;
	for (;;)
	{
		if (total + 1 >= sizeof(buf)) break;
		ssize_t n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0) break;
		total += (size_t)n;
	}
	close(pipefd[0]);
	buf[total] = '\0';

	int status = 0;
	while (waitpid(pid, &status, 0) < 0)
	{
		if (errno != EINTR) return false;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
	{
		return false;
	}

	bool saw_ptr_align = false;
	char *p = buf;
	while (*p)
	{
		char *nl = strchr(p, '\n');
		if (nl) *nl = '\0';
		size_t line_len = strlen(p);
		if (line_len > 0 && p[line_len - 1] == '\r') p[line_len - 1] = '\0';
		char *eq = strchr(p, '=');
		if (eq)
		{
			*eq = '\0';
			const char *k = p;
			const char *v = eq + 1;
			if (strcmp(k, "triple") == 0) snprintf(out->triple, sizeof(out->triple), "%s", v);
			else if (strcmp(k, "arch") == 0) snprintf(out->arch, sizeof(out->arch), "%s", v);
			else if (strcmp(k, "os") == 0) snprintf(out->os, sizeof(out->os), "%s", v);
			else if (strcmp(k, "abi") == 0) snprintf(out->abi, sizeof(out->abi), "%s", v);
			else if (strcmp(k, "obj_format") == 0) snprintf(out->obj_format, sizeof(out->obj_format), "%s", v);
			else if (strcmp(k, "pal") == 0) snprintf(out->pal, sizeof(out->pal), "%s", v);
			else if (strcmp(k, "ptr_bytes") == 0) out->ptr_bytes = atoi(v);
			else if (strcmp(k, "ptr_align") == 0) { out->ptr_align = atoi(v); saw_ptr_align = true; }
			else if (strcmp(k, "c_int_bytes") == 0) out->c_int_bytes = atoi(v);
			else if (strcmp(k, "endian") == 0) out->is_big_endian = (strcmp(v, "big") == 0);
		}
		if (!nl) break;
		p = nl + 1;
	}
	if (!saw_ptr_align) out->ptr_align = out->ptr_bytes;
	return out->triple[0] != '\0' && out->arch[0] != '\0' && out->os[0] != '\0';
}

ArchOsTarget pir_target_info_to_arch_os(const PirTargetInfo *info)
{
	if (!info || !info->arch[0] || !info->os[0]) return default_target;
	const char *a = info->arch;
	const char *o = info->os;

	if (strcmp(a, "wasm32") == 0) return WASM32;

	if (strcmp(o, "macos") == 0)
	{
		if (strcmp(a, "aarch64") == 0) return MACOS_AARCH64;
		if (strcmp(a, "x86_64") == 0)  return MACOS_X64;
		return MACOS_X64;
	}
	if (strcmp(o, "windows") == 0)
	{
		if (strcmp(a, "aarch64") == 0) return WINDOWS_AARCH64;
		if (strcmp(a, "x86_64") == 0 && strcmp(info->abi, "gnu") == 0) return MINGW_X64;
		return WINDOWS_X64;
	}
	if (strcmp(o, "linux") == 0)
	{
		if (strcmp(a, "aarch64") == 0) return LINUX_AARCH64;
		if (strcmp(a, "x86_64") == 0)  return LINUX_X64;
		if (strcmp(a, "riscv64") == 0) return LINUX_RISCV64;
		if (strcmp(a, "riscv32") == 0) return LINUX_RISCV32;
		if (strcmp(a, "i386") == 0)    return LINUX_X86;
		return info->ptr_bytes <= 4 ? LINUX_X86 : LINUX_X64;
	}
	if (strcmp(o, "freebsd") == 0)
	{
		return info->ptr_bytes <= 4 ? FREEBSD_X86 : FREEBSD_X64;
	}
	if (strcmp(o, "openbsd") == 0)
	{
		return info->ptr_bytes <= 4 ? OPENBSD_X86 : OPENBSD_X64;
	}
	if (strcmp(o, "netbsd") == 0)
	{
		if (strcmp(a, "aarch64") == 0) return NETBSD_AARCH64;
		return info->ptr_bytes <= 4 ? NETBSD_X86 : NETBSD_X64;
	}
	if (strcmp(o, "dragonfly") == 0)
	{
		return FREEBSD_X64;
	}
	/* baremetal / elf */
	if (strcmp(a, "aarch64") == 0) return ELF_AARCH64;
	if (strcmp(a, "x86_64") == 0)  return ELF_X64;
	if (strcmp(a, "i386") == 0)    return ELF_X86;
	if (strcmp(a, "riscv64") == 0) return ELF_RISCV64;
	if (strcmp(a, "riscv32") == 0) return ELF_RISCV32;
	/* Note: upstream c3c rejects ELF_XTENSA when built with LLVM_AVAILABLE=0;
	 * ELF_X86 shares the exact 32-bit little-endian ELF data layout. */
	if (strcmp(a, "avr") == 0 || info->ptr_bytes <= 2) return ELF_AVR;
	return info->ptr_bytes <= 4 ? ELF_X86 : ELF_X64;
}

ArchOsTarget pir_target_to_arch_os(const char *triple)
{
	if (!triple || !*triple) return default_target;
	ArchOsTarget parsed = arch_os_target_from_string(triple);
	return parsed != ARCH_OS_TARGET_DEFAULT ? parsed : default_target;
}

void pir_type_setup_hook(PlatformTarget *target)
{
	/* Synchronize upstream c3c platform endianness and pointer layout with pirc's
	 * PirTargetInfo before type_setup() and update_feature_flags() run, so
	 * $env::BIG_ENDIAN and pointer alignment match cross targets like s390x/msp430. */
	if (g_pir_bridge.target_triple)
	{
		target->big_endian = g_pir_bridge.is_big_endian;
		if (g_pir_bridge.ptr_bytes > 0)
		{
			unsigned pbits = (unsigned)(g_pir_bridge.ptr_bytes * 8);
			unsigned pal_bits = (unsigned)((g_pir_bridge.ptr_align > 0 ? g_pir_bridge.ptr_align : g_pir_bridge.ptr_bytes) * 8);
			target->width_pointer = pbits;
			target->align_pointer = (AlignData){ pal_bits, pal_bits };
		}
	}
	type_setup(target);
}
