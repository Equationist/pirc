/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
		uint32_t shift      = (uint32_t)(14 - exp);
		uint32_t half       = mant >> shift;
		uint32_t round_bit  = (mant >> (shift - 1)) & 1u;
		uint32_t sticky     = (mant & ((1u << (shift - 1)) - 1u)) != 0;
		if (round_bit && (sticky || (half & 1u))) half++;
		return (uint16_t)(sign | half);
	}
	if (exp >= 31)
	{
		return (uint16_t)(sign | 0x7c00u);
	}
	uint32_t half      = mant >> 13;
	uint32_t rem       = mant & 0x1fffu;
	if (rem > 0x1000u || (rem == 0x1000u && (half & 1u)))
	{
		half++;
		if (half >= 0x400u)
		{
			half = 0;
			exp++;
			if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
		}
	}
	return (uint16_t)(sign | ((uint32_t)exp << 10) | half);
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
	pir_buf_printf(&ctx->files_buf, ".file %d, ", fid);
	pir_emit_quoted_bytes(&ctx->files_buf, (const uint8_t *)path, strlen(path));
	pir_buf_append_char(&ctx->files_buf, '\n');
	return fid;
}

int pir_ensure_default_file(PirContext *ctx)
{
	if (ctx->next_file_id > 0) return 0;
	if (vec_size(compiler.context.loaded_sources) > 0)
	{
		return pir_register_file(ctx, 0);
	}
	int fid = ctx->next_file_id++;
	pir_buf_printf(&ctx->files_buf, ".file %d, \"<unknown>\"\n", fid);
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
	if (f->dbg_sp_name)
	{
		pir_buf_printf(&f->body_buf, "    .loc %d, %d, %d, scope !%s\n", fid, line, col, f->dbg_sp_name);
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    .loc %d, %d, %d\n", fid, line, col);
	}
}

void pir_dbg_init_cu(PirContext *ctx)
{
	if (!ctx || !ctx->emit_debug_loc || ctx->dbg_cu_emitted) return;
	ctx->dbg_cu_emitted = true;
	char cwd[1024];
	if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
	const char *prod = str_printf("c3-pir %s", COMPILER_VERSION);
	pir_buf_append(&ctx->dbg_buf, ".dbg_cu !cu0, producer=");
	pir_emit_quoted_bytes(&ctx->dbg_buf, (const uint8_t *)prod, strlen(prod));
	pir_buf_append(&ctx->dbg_buf, ", lang=\"c3\", dir=");
	pir_emit_quoted_bytes(&ctx->dbg_buf, (const uint8_t *)cwd, strlen(cwd));
	pir_buf_append(&ctx->dbg_buf, ", opt=0\n");
}

static const char *emit_dbg_base_cached(PirContext *ctx, const char *id, const char *name, unsigned bits, const char *enc)
{
	const char *key = pir_intern(id);
	const char *existing = (const char *)htable_get(&ctx->dbg_base_types, (void *)key);
	if (existing) return existing;
	const char *ref = pir_intern(str_printf("!%s", key));
	htable_set(&ctx->dbg_base_types, (void *)key, (void *)ref);
	pir_buf_printf(&ctx->dbg_buf, ".dbg_base !%s, name=", key);
	pir_emit_quoted_bytes(&ctx->dbg_buf, (const uint8_t *)name, strlen(name));
	pir_buf_printf(&ctx->dbg_buf, ", bits=%u, enc=%s\n", bits ? bits : 8u, enc);
	return ref;
}

const char *pir_dbg_type_ref(PirContext *ctx, Type *t)
{
	pir_dbg_init_cu(ctx);
	if (!pir_valid_type(t)) return emit_dbg_base_cached(ctx, "t_u8", "char", 8, "unsigned");
	t = pir_lower_type(t);
	switch (t->type_kind)
	{
		case TYPE_BOOL: return emit_dbg_base_cached(ctx, "t_bool", "bool", 8, "bool");
		case TYPE_I8:   return emit_dbg_base_cached(ctx, "t_i8", "ichar", 8, "signed");
		case TYPE_U8:   return emit_dbg_base_cached(ctx, "t_u8", "char", 8, "unsigned");
		case TYPE_I16:  return emit_dbg_base_cached(ctx, "t_i16", "short", 16, "signed");
		case TYPE_U16:  return emit_dbg_base_cached(ctx, "t_u16", "ushort", 16, "unsigned");
		case TYPE_I32:  return emit_dbg_base_cached(ctx, "t_i32", "int", 32, "signed");
		case TYPE_U32:  return emit_dbg_base_cached(ctx, "t_u32", "uint", 32, "unsigned");
		case TYPE_I64:  return emit_dbg_base_cached(ctx, "t_i64", "long", 64, "signed");
		case TYPE_U64:  return emit_dbg_base_cached(ctx, "t_u64", "ulong", 64, "unsigned");
		case TYPE_I128: return emit_dbg_base_cached(ctx, "t_i128", "int128", 128, "signed");
		case TYPE_U128: return emit_dbg_base_cached(ctx, "t_u128", "uint128", 128, "unsigned");
		case TYPE_F16:  return emit_dbg_base_cached(ctx, "t_f16", "float16", 16, "float");
		case TYPE_BF16: return emit_dbg_base_cached(ctx, "t_bf16", "bfloat", 16, "float");
		case TYPE_F32:  return emit_dbg_base_cached(ctx, "t_f32", "float", 32, "float");
		case TYPE_F64:  return emit_dbg_base_cached(ctx, "t_f64", "double", 64, "float");
		case TYPE_F128: return emit_dbg_base_cached(ctx, "t_f128", "float128", 128, "float");
		case TYPE_POINTER:
		case TYPE_FUNC_PTR:
		case TYPE_ANYFAULT:
		case TYPE_TYPEID:
			return emit_dbg_base_cached(ctx, "t_ptr", "ptr", (unsigned)(ctx->ptr_bytes * 8), "address");
		default:
		{
			size_t sz = pir_type_size(t);
			unsigned bits = (unsigned)(sz > 0 ? sz * 8 : 8);
			char idbuf[64];
			snprintf(idbuf, sizeof(idbuf), "t_agg_%u", bits);
			return emit_dbg_base_cached(ctx, idbuf, t->name ? t->name : "aggregate", bits, "unsigned");
		}
	}
}

const char *pir_dbg_emit_proc(PirContext *ctx, Decl *fn, const char *sym, int *out_fid, int *out_line)
{
	if (!ctx || !ctx->emit_debug_loc || !fn) return NULL;
	pir_dbg_init_cu(ctx);

	int fid  = -1;
	int line = 1;
	if (fn->loc)
	{
		SourceLoc *sl = sourcelocptr(fn->loc);
		if (sl && sl->row > 0 && (sl->file_id == STDIN_FILE_ID || sl->file_id < vec_size(compiler.context.loaded_sources)))
		{
			fid  = pir_register_file(ctx, sl->file_id);
			line = (int)sl->row;
		}
	}
	if (fid < 0)
	{
		fid = pir_ensure_default_file(ctx);
	}
	if (out_fid)  *out_fid  = fid;
	if (out_line) *out_line = line;

	Signature *sig = &fn->func_decl.signature;
	Type *orig_ret = typeget(sig->rtype);
	Type *low_ret  = pir_valid_type(orig_ret) ? pir_lower_type(orig_ret) : type_void;
	const char *ret_ref = pir_type_is_zst(low_ret) ? "void" : pir_dbg_type_ref(ctx, low_ret);

	int pcount = vec_size(sig->params);
	const char **prefs = pcount > 0 ? (const char **)calloc((size_t)pcount, sizeof(const char *)) : NULL;
	int pvalid = 0;
	for (int i = 0; i < pcount; i++)
	{
		Type *pt = pir_decl_type(sig->params[i]);
		if (pir_type_is_zst(pt)) continue;
		prefs[pvalid++] = pir_dbg_type_ref(ctx, pt);
	}

	int id = ctx->next_dbg_id++;
	pir_buf_printf(&ctx->dbg_buf, ".dbg_proc_type !ft_%d, ret=%s, params=(", id, ret_ref);
	for (int i = 0; i < pvalid; i++)
	{
		if (i > 0) pir_buf_append(&ctx->dbg_buf, ", ");
		pir_buf_append(&ctx->dbg_buf, prefs[i]);
	}
	pir_buf_append(&ctx->dbg_buf, ")\n");
	free(prefs);

	const char *src_name = (fn->name && fn->name[0]) ? fn->name : (sym ? sym : "anon");
	const char *link_name = sym ? sym : src_name;
	pir_buf_printf(&ctx->dbg_buf, ".dbg_proc !sp_%d, name=", id);
	pir_emit_quoted_bytes(&ctx->dbg_buf, (const uint8_t *)src_name, strlen(src_name));
	pir_buf_append(&ctx->dbg_buf, ", link=");
	pir_emit_quoted_bytes(&ctx->dbg_buf, (const uint8_t *)link_name, strlen(link_name));
	pir_buf_printf(&ctx->dbg_buf, ", file=%d, line=%d, type=!ft_%d, scope=!cu0\n", fid, line, id);

	return pir_intern(str_printf("sp_%d", id));
}

void pir_dbg_emit_var(PirFunc *f, Decl *decl, int slot_reg, int arg_idx)
{
	if (!f || !f->ctx->emit_debug_loc || !f->dbg_sp_name || !decl || slot_reg == 0) return;
	if (decl->decl_kind != DECL_VAR || !decl->name || !decl->name[0] || decl->name[0] == '$') return;

	PirContext *ctx = f->ctx;
	int fid  = f->dbg_file_id;
	int line = f->dbg_line > 0 ? f->dbg_line : 1;
	if (decl->loc)
	{
		SourceLoc *sl = sourcelocptr(decl->loc);
		if (sl && sl->row > 0 && (sl->file_id == STDIN_FILE_ID || sl->file_id < vec_size(compiler.context.loaded_sources)))
		{
			fid  = pir_register_file(ctx, sl->file_id);
			line = (int)sl->row;
		}
	}
	if (fid < 0) fid = pir_ensure_default_file(ctx);

	const char *tref = pir_dbg_type_ref(ctx, pir_decl_type(decl));
	int vid = ctx->next_dbg_id++;
	pir_buf_printf(&ctx->dbg_buf, ".dbg_var !v_%d, name=", vid);
	pir_emit_quoted_bytes(&ctx->dbg_buf, (const uint8_t *)decl->name, strlen(decl->name));
	pir_buf_printf(&ctx->dbg_buf, ", type=%s, file=%d, line=%d, scope=!%s", tref, fid, line, f->dbg_sp_name);
	if (arg_idx > 0)
	{
		pir_buf_printf(&ctx->dbg_buf, ", arg=%d", arg_idx);
	}
	pir_buf_append_char(&ctx->dbg_buf, '\n');

	pir_buf_printf(&f->alloca_buf, "    .dbg_declare !v_%d, %%v%d\n", vid, slot_reg);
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
