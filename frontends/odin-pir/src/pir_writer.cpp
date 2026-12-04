/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * PIR v1.0.0 text formatting, lossless float hex literals, target info querying,
 * and Odin TargetMetrics mapping.
 */

#include "pir_internal.hpp"
#include <unistd.h>

/* =========================================================================
 * Growable text buffer
 * ========================================================================= */

static void pir_buf_init(PirBuf *b) {
	b->data = nullptr;
	b->len  = 0;
	b->cap  = 0;
}

static void pir_buf_free(PirBuf *b) {
	std::free(b->data);
	b->data = nullptr;
	b->len  = 0;
	b->cap  = 0;
}

static void pir_buf_clear(PirBuf *b) {
	b->len = 0;
	if (b->data) b->data[0] = '\0';
}

static void pir_buf_reserve(PirBuf *b, size_t extra) {
	size_t need = b->len + extra + 1;
	if (need <= b->cap) return;
	size_t ncap = b->cap ? b->cap : 4096;
	while (ncap < need) ncap *= 2;
	char *nd = static_cast<char *>(std::realloc(b->data, ncap));
	if (!nd) {
		std::fprintf(stderr, "odin-pir: out of memory\n");
		std::exit(1);
	}
	b->data = nd;
	b->cap  = ncap;
}

static void pir_buf_putn(PirBuf *b, const char *s, size_t n) {
	if (!s || n == 0) return;
	pir_buf_reserve(b, n);
	std::memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void pir_buf_puts(PirBuf *b, const char *s) {
	if (!s) return;
	pir_buf_putn(b, s, std::strlen(s));
}

static void pir_buf_putc(PirBuf *b, char c) {
	pir_buf_reserve(b, 1);
	b->data[b->len++] = c;
	b->data[b->len]   = '\0';
}

static void pir_buf_vprintf(PirBuf *b, const char *fmt, va_list ap) {
	va_list ap2;
	va_copy(ap2, ap);
	int n = std::vsnprintf(nullptr, 0, fmt, ap2);
	va_end(ap2);
	if (n <= 0) return;
	pir_buf_reserve(b, static_cast<size_t>(n));
	std::vsnprintf(b->data + b->len, static_cast<size_t>(n) + 1, fmt, ap);
	b->len += static_cast<size_t>(n);
}

static void pir_buf_printf(PirBuf *b, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	pir_buf_vprintf(b, fmt, ap);
	va_end(ap);
}

/* =========================================================================
 * PIR symbol & string formatting
 * ========================================================================= */

static bool pir_is_ident_start(unsigned char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool pir_is_ident_cont(unsigned char c) {
	return pir_is_ident_start(c) || (c >= '0' && c <= '9');
}

static bool pir_sym_needs_quoting(const char *name) {
	if (!name || !name[0]) return true;
	if (!pir_is_ident_start(static_cast<unsigned char>(name[0]))) return true;
	for (const char *p = name + 1; *p; p++) {
		if (!pir_is_ident_cont(static_cast<unsigned char>(*p))) return true;
	}
	return false;
}

static void pir_buf_sym(PirBuf *b, const char *name) {
	pir_buf_putc(b, '@');
	if (!pir_sym_needs_quoting(name)) {
		pir_buf_puts(b, name);
		return;
	}
	pir_buf_putc(b, '"');
	for (const unsigned char *p = reinterpret_cast<const unsigned char *>(name); *p; p++) {
		if (*p == '\\' || *p == '"') {
			pir_buf_putc(b, '\\');
			pir_buf_putc(b, static_cast<char>(*p));
		} else if (*p < 0x20 || *p >= 0x7f) {
			pir_buf_printf(b, "\\x%02x", *p);
		} else {
			pir_buf_putc(b, static_cast<char>(*p));
		}
	}
	pir_buf_putc(b, '"');
}

static void pir_buf_sym_str(PirBuf *b, const std::string &name) {
	pir_buf_sym(b, name.c_str());
}

static void pir_buf_quoted_bytes(PirBuf *b, const uint8_t *bytes, size_t len) {
	pir_buf_putc(b, '"');
	for (size_t i = 0; i < len; i++) {
		uint8_t c = bytes[i];
		switch (c) {
		case '\\': pir_buf_puts(b, "\\\\"); break;
		case '"':  pir_buf_puts(b, "\\\""); break;
		case '\n': pir_buf_puts(b, "\\n");  break;
		case '\r': pir_buf_puts(b, "\\r");  break;
		case '\t': pir_buf_puts(b, "\\t");  break;
		case '\0': pir_buf_puts(b, "\\0");  break;
		default:
			if (c >= 0x20 && c < 0x7f) {
				pir_buf_putc(b, static_cast<char>(c));
			} else {
				pir_buf_printf(b, "\\x%02x", static_cast<unsigned>(c));
			}
			break;
		}
	}
	pir_buf_putc(b, '"');
}

static void pir_buf_quoted_str(PirBuf *b, const char *s) {
	if (!s) {
		pir_buf_puts(b, "\"\"");
		return;
	}
	pir_buf_quoted_bytes(b, reinterpret_cast<const uint8_t *>(s), std::strlen(s));
}

/* =========================================================================
 * Lossless IEEE 754 float bit-pattern formatting
 * ========================================================================= */

static std::string pir_format_f32_hex(float v) {
	uint32_t bits = 0;
	std::memcpy(&bits, &v, sizeof(bits));
	char buf[32];
	std::snprintf(buf, sizeof(buf), "f32:0x%08" PRIx32, bits);
	return std::string(buf);
}

static std::string pir_format_f64_hex(double v) {
	uint64_t bits = 0;
	std::memcpy(&bits, &v, sizeof(bits));
	char buf[32];
	std::snprintf(buf, sizeof(buf), "f64:0x%016" PRIx64, bits);
	return std::string(buf);
}

static std::string pir_format_f16_hex(uint16_t bits) {
	char buf[32];
	std::snprintf(buf, sizeof(buf), "f16:0x%04" PRIx16, bits);
	return std::string(buf);
}

static uint16_t pir_f32_to_f16_bits(float f) {
	uint32_t x = 0;
	std::memcpy(&x, &f, sizeof(x));
	uint32_t sign = (x >> 16) & 0x8000u;
	int32_t  exp  = static_cast<int32_t>((x >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = x & 0x7fffffu;
	if (exp <= 0) {
		if (exp < -10) return static_cast<uint16_t>(sign);
		mant |= 0x800000u;
		uint32_t shift = static_cast<uint32_t>(14 - exp);
		uint32_t round_bit = 1u << (shift - 1);
		uint32_t res = mant >> shift;
		if ((mant & (round_bit - 1)) != 0 || (res & 1u) != 0) {
			if (mant & round_bit) res++;
		}
		return static_cast<uint16_t>(sign | res);
	} else if (exp == 0xff - 127 + 15) {
		if (mant == 0) return static_cast<uint16_t>(sign | 0x7c00u);
		return static_cast<uint16_t>(sign | 0x7e00u | (mant >> 13));
	} else if (exp >= 31) {
		return static_cast<uint16_t>(sign | 0x7c00u);
	}
	uint32_t res = (static_cast<uint32_t>(exp) << 10) | (mant >> 13);
	if ((mant & 0x1fffu) > 0x1000u || ((mant & 0x1fffu) == 0x1000u && (res & 1u))) {
		res++;
	}
	return static_cast<uint16_t>(sign | res);
}

static float pir_f16_bits_to_f32(uint16_t h) {
	uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
	uint32_t exp  = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	uint32_t out  = 0;
	if (exp == 0) {
		if (mant == 0) {
			out = sign;
		} else {
			exp = 1;
			while ((mant & 0x400u) == 0) { mant <<= 1; exp--; }
			mant &= 0x3ffu;
			out = sign | ((exp + 127 - 15) << 23) | (mant << 13);
		}
	} else if (exp == 31) {
		out = sign | 0x7f800000u | (mant << 13);
	} else {
		out = sign | ((exp + 127 - 15) << 23) | (mant << 13);
	}
	float f = 0.0f;
	std::memcpy(&f, &out, sizeof(f));
	return f;
}

/* =========================================================================
 * Target triple querying & Odin TargetMetrics mapping
 * ========================================================================= */

static const char *pir_default_host_triple(void) {
#if defined(__APPLE__)
#  if defined(__aarch64__) || defined(__arm64__)
	return "aarch64-apple-darwin";
#  else
	return "x86_64-apple-darwin";
#  endif
#elif defined(__FreeBSD__)
#  if defined(__aarch64__)
	return "aarch64-unknown-freebsd";
#  else
	return "x86_64-unknown-freebsd";
#  endif
#elif defined(__OpenBSD__)
#  if defined(__aarch64__)
	return "aarch64-unknown-openbsd";
#  else
	return "x86_64-unknown-openbsd";
#  endif
#else
#  if defined(__aarch64__)
	return "aarch64-unknown-linux-gnu";
#  elif defined(__riscv) && __riscv_xlen == 64
	return "riscv64-unknown-linux-gnu";
#  else
	return "x86_64-unknown-linux-gnu";
#  endif
#endif
}

static bool pir_query_target_info(const char *pirc_path, const char *req_triple, PirTargetInfo *out) {
	std::memset(out, 0, sizeof(*out));
	const char *triple = (req_triple && req_triple[0]) ? req_triple : pir_default_host_triple();
	std::snprintf(out->triple, sizeof(out->triple), "%s", triple);
	out->ptr_bytes   = 8;
	out->ptr_align   = 8;
	out->c_int_bytes = 4;
	out->is_big_endian = false;

	if (pirc_path && pirc_path[0]) {
		std::string cmd = std::string("\"") + pirc_path + "\" --target=\"" + triple + "\" --print-target-info 2>/dev/null";
		FILE *fp = popen(cmd.c_str(), "r");
		if (fp) {
			char line[256];
			bool got_any = false;
			while (std::fgets(line, sizeof(line), fp)) {
				size_t n = std::strlen(line);
				while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
				char *eq = std::strchr(line, '=');
				if (!eq) continue;
				*eq = '\0';
				const char *k = line;
				const char *v = eq + 1;
				got_any = true;
				if (std::strcmp(k, "triple") == 0) std::snprintf(out->triple, sizeof(out->triple), "%s", v);
				else if (std::strcmp(k, "arch") == 0) std::snprintf(out->arch, sizeof(out->arch), "%s", v);
				else if (std::strcmp(k, "os") == 0) std::snprintf(out->os, sizeof(out->os), "%s", v);
				else if (std::strcmp(k, "abi") == 0) std::snprintf(out->abi, sizeof(out->abi), "%s", v);
				else if (std::strcmp(k, "obj_format") == 0) std::snprintf(out->obj_format, sizeof(out->obj_format), "%s", v);
				else if (std::strcmp(k, "pal") == 0) std::snprintf(out->pal, sizeof(out->pal), "%s", v);
				else if (std::strcmp(k, "ptr_bytes") == 0) out->ptr_bytes = std::atoi(v);
				else if (std::strcmp(k, "ptr_align") == 0) out->ptr_align = std::atoi(v);
				else if (std::strcmp(k, "c_int_bytes") == 0) out->c_int_bytes = std::atoi(v);
				else if (std::strcmp(k, "endian") == 0) out->is_big_endian = (std::strcmp(v, "big") == 0);
			}
			int rc = pclose(fp);
			if (rc == 0 && got_any) return true;
		}
	}

	/* Fallback heuristic parsing from triple if pirc was not queried */
	if (std::strncmp(triple, "aarch64", 7) == 0 || std::strncmp(triple, "arm64", 5) == 0) {
		std::snprintf(out->arch, sizeof(out->arch), "arm64");
	} else if (std::strncmp(triple, "x86_64", 6) == 0 || std::strncmp(triple, "amd64", 5) == 0) {
		std::snprintf(out->arch, sizeof(out->arch), "x64");
	} else if (std::strncmp(triple, "riscv64", 7) == 0) {
		std::snprintf(out->arch, sizeof(out->arch), "rv64");
	} else if (std::strncmp(triple, "i386", 4) == 0 || std::strncmp(triple, "i686", 4) == 0) {
		std::snprintf(out->arch, sizeof(out->arch), "i386");
		out->ptr_bytes = 4;
		out->ptr_align = 4;
	} else {
		std::snprintf(out->arch, sizeof(out->arch), "x64");
	}

	if (std::strstr(triple, "darwin") || std::strstr(triple, "macos")) {
		std::snprintf(out->os, sizeof(out->os), "darwin");
	} else if (std::strstr(triple, "windows") || std::strstr(triple, "mingw") || std::strstr(triple, "msvc")) {
		std::snprintf(out->os, sizeof(out->os), "windows");
	} else if (std::strstr(triple, "freebsd")) {
		std::snprintf(out->os, sizeof(out->os), "freebsd");
	} else if (std::strstr(triple, "openbsd")) {
		std::snprintf(out->os, sizeof(out->os), "openbsd");
	} else {
		std::snprintf(out->os, sizeof(out->os), "linux");
	}
	return true;
}

static TargetMetrics *pir_target_info_to_odin_metrics(const PirTargetInfo *info) {
	bool is_darwin  = (std::strcmp(info->os, "darwin") == 0 || std::strcmp(info->os, "macos") == 0 ||
	                   std::strstr(info->triple, "darwin") != nullptr);
	bool is_windows = (std::strcmp(info->os, "windows") == 0);
	bool is_freebsd = (std::strcmp(info->os, "freebsd") == 0);
	bool is_openbsd = (std::strcmp(info->os, "openbsd") == 0);
	bool is_arm64   = (std::strcmp(info->arch, "arm64") == 0 || std::strcmp(info->arch, "aarch64") == 0);
	bool is_x64     = (std::strcmp(info->arch, "x64") == 0 || std::strcmp(info->arch, "x86_64") == 0 || std::strcmp(info->arch, "amd64") == 0);
	bool is_rv64    = (std::strcmp(info->arch, "rv64") == 0 || std::strcmp(info->arch, "riscv64") == 0);
	bool is_i386    = (std::strcmp(info->arch, "i386") == 0 || std::strcmp(info->arch, "x86") == 0);
	bool is_arm32   = (std::strcmp(info->arch, "arm32") == 0 || std::strcmp(info->arch, "thumb2") == 0);

	if (is_darwin) {
		return is_arm64 ? &target_darwin_arm64 : &target_darwin_amd64;
	}
	if (is_windows) {
		if (is_i386)  return &target_windows_i386;
		return &target_windows_amd64;
	}
	if (is_freebsd) {
		if (is_arm64) return &target_freebsd_arm64;
		if (is_i386)  return &target_freebsd_i386;
		return &target_freebsd_amd64;
	}
	if (is_openbsd) {
		return &target_openbsd_amd64;
	}
	if (is_rv64)  return &target_linux_riscv64;
	if (is_arm64) return &target_linux_arm64;
	if (is_arm32) return &target_linux_arm32;
	if (is_i386)  return &target_linux_i386;
	if (is_x64)   return &target_linux_amd64;
	return &target_linux_amd64;
}
