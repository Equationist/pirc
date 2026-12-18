/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * `hare-pir`: Zero-upstream-edits Hare checked-AST -> PIR v1.0.0 HIR compiler driver.
 *
 * Links directly against unmodified upstream harec's 13 pure frontend files
 * (lex, parse, check, eval, expr, types, type_store, typedef, scope, mod,
 * identifier, utf8, util) — zero QBE code — and drives `gen_pir` -> `pirc`.
 */

#include "../../common/pir_bridge_common.h"

#include "arch.h"
#include "ast.h"
#include "check.h"
#include "gen_pir.h"
#include "identifier.h"
#include "lex.h"
#include "parse.h"
#include "type_store.h"
#include "typedef.h"
#include "types.h"
#include "util.h"

enum output_mode {
	OM_EXECUTABLE = 0,
	OM_EMIT_PIR,
	OM_VERIFY_HIR,
	OM_INTERP,
	OM_EMIT_ASM,
	OM_EMIT_OBJ,
};

static void
usage(const char *argv0)
{
	fprintf(stderr,
		"hare-pir — Zero-upstream-edits Hare Checked-AST -> PIR v1.0.0 Compiler\n\n"
		"Usage:\n"
		"  %s [options] <input.ha...> [-o <output>]\n\n"
		"PIR / pirc Options:\n"
		"  --emit-pir             Emit PIR v1.0.0 HIR text (stdout or -o <file>)\n"
		"  --verify-hir           Verify emitted PIR HIR using pirc --verify-hir\n"
		"  --interp               Execute via pirc --interp (with PIR interp runtime)\n"
		"  -S, --emit-asm         Emit target assembly via pirc\n"
		"  -c                     Emit native object file (.o)\n"
		"  -O0 | -O1 | -O2 | -O3  Optimization level for pirc (default: -O0)\n"
		"  --target=<triple>      PIR target triple (default: host triple)\n"
		"  --pirc=<path>          Override pirc binary path (or set $PIRC)\n"
		"  -g, --debug            Emit PIR .file/.loc/.dbg_* debug metadata\n"
		"  -o, --output <path>    Output file path\n"
		"  -l<lib>                Link extra library\n"
		"  --no-rt                Do not auto-link hare_pir_rt.c\n"
		"  --no-main-wrapper      Do not wrap Hare `export fn main() void` in C `int main()`\n\n"
		"Upstream harec Frontend Options:\n"
		"  -a <arch>              Set Hare frontend architecture (aarch64/x86_64/riscv64/ppc64le)\n"
		"  -D <ident[:type]=val>  Define a compile-time constant\n"
		"  -M <path>              Strip module path prefix from error messages\n"
		"  -m <symbol>            Set symbol of hosted main function\n"
		"  -N <namespace>         Override namespace for module\n"
		"  -T                     Emit @test functions\n"
		"  -t <typedefs>          Emit module .td typedefs file\n"
		"  -v, --version          Print version and exit\n"
		"  -h, --help             Show this help\n",
		argv0);
}

static enum arch
arch_from_pirc_arch(const char *arch)
{
	if (strcmp(arch, "aarch64") == 0) return AARCH64;
	if (strcmp(arch, "x86_64") == 0) return X86_64;
	if (strcmp(arch, "riscv64") == 0) return RISCV64;
	if (strcmp(arch, "powerpc64le") == 0) return PPC64LE;
	/* Other 64-bit little-endian arches (e.g. loongarch64, mips64el) share LP64 LE layout */
	return X86_64;
}

static bool
parse_arch_name(const char *s, enum arch *out)
{
	if (strcmp(s, "aarch64") == 0) { *out = AARCH64; return true; }
	if (strcmp(s, "ppc64le") == 0) { *out = PPC64LE; return true; }
	if (strcmp(s, "riscv64") == 0) { *out = RISCV64; return true; }
	if (strcmp(s, "x86_64") == 0)  { *out = X86_64;  return true; }
	return false;
}

static bool
has_suffix(const char *s, const char *sfx)
{
	size_t sl = strlen(s), xl = strlen(sfx);
	return sl >= xl && strcmp(s + sl - xl, sfx) == 0;
}

static void
dirname_of(const char *path, char *out, size_t out_sz)
{
	const char *slash = strrchr(path, '/');
	if (!slash) {
		snprintf(out, out_sz, ".");
		return;
	}
	size_t n = (size_t)(slash - path);
	if (n == 0) n = 1;
	if (n >= out_sz) n = out_sz - 1;
	memcpy(out, path, n);
	out[n] = '\0';
}

static void
resolve_self_dir(const char *argv0, char *frontend_dir, size_t fsz,
                 char *repo_root, size_t rsz)
{
	char resolved[PATH_MAX];
	if (realpath(argv0, resolved)) {
		char bindir[PATH_MAX], parent1[PATH_MAX], parent2[PATH_MAX];
		dirname_of(resolved, bindir, sizeof(bindir));      /* .../frontends/hare-pir/bin */
		dirname_of(bindir, frontend_dir, fsz);             /* .../frontends/hare-pir */
		dirname_of(frontend_dir, parent1, sizeof(parent1));/* .../frontends */
		dirname_of(parent1, parent2, sizeof(parent2));     /* .../<repo> */
		snprintf(repo_root, rsz, "%s", parent2);
		return;
	}
	snprintf(frontend_dir, fsz, "frontends/hare-pir");
	snprintf(repo_root, rsz, ".");
}

/* Extract the `@sym` (or `@"..."`) token from a top-level `.proc ...` line. */
static bool
extract_proc_sym(const char *line, char *out, size_t out_sz)
{
	if (strncmp(line, ".proc ", 6) != 0) {
		return false;
	}
	const char *p = line + 6;
	while (*p == ' ' || *p == '\t') ++p;
	if (strncmp(p, "extern ", 7) == 0) p += 7;
	else if (strncmp(p, "export ", 7) == 0) p += 7;
	else if (strncmp(p, "hidden ", 7) == 0) p += 7;
	else if (strncmp(p, "weak ", 5) == 0) p += 5;
	while (*p == ' ' || *p == '\t') ++p;
	if (*p != '@') {
		return false;
	}
	const char *start = p++;
	if (*p == '"') {
		++p;
		while (*p && *p != '"') {
			if (*p == '\\' && p[1]) ++p;
			++p;
		}
		if (*p == '"') ++p;
	} else {
		while (*p && *p != ' ' && *p != '\t' && *p != '(' && *p != '\n' && *p != '\r') {
			++p;
		}
	}
	size_t n = (size_t)(p - start);
	if (n == 0 || n >= out_sz) {
		return false;
	}
	memcpy(out, start, n);
	out[n] = '\0';
	return true;
}

/* Append the interpreter PIR runtime to `dst`, skipping `.target` lines and
 * any `.proc extern` declarations whose symbol is already declared/defined in `dst`. */
static bool
append_interp_rt(FILE *dst, const char *src_path)
{
	if (fflush(dst) != 0 || fseek(dst, 0, SEEK_SET) != 0) {
		return false;
	}
	char **seen = NULL;
	size_t nseen = 0, cap_seen = 0;
	char line[4096], sym[512];
	while (fgets(line, sizeof(line), dst)) {
		if (extract_proc_sym(line, sym, sizeof(sym))) {
			if (nseen == cap_seen) {
				cap_seen = cap_seen ? cap_seen * 2 : 32;
				seen = xrealloc(seen, cap_seen * sizeof(*seen));
			}
			seen[nseen++] = xstrdup(sym);
		}
	}
	if (fseek(dst, 0, SEEK_END) != 0) {
		for (size_t i = 0; i < nseen; ++i) free(seen[i]);
		free(seen);
		return false;
	}

	FILE *f = fopen(src_path, "r");
	if (!f) {
		fprintf(stderr, "hare-pir: unable to open '%s': %s\n", src_path, strerror(errno));
		for (size_t i = 0; i < nseen; ++i) free(seen[i]);
		free(seen);
		return false;
	}
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, ".target ", 8) == 0 || strncmp(line, "target ", 7) == 0) {
			continue;
		}
		if (strncmp(line, ".proc extern ", 13) == 0 &&
		    extract_proc_sym(line, sym, sizeof(sym))) {
			bool dup = false;
			for (size_t i = 0; i < nseen; ++i) {
				if (strcmp(seen[i], sym) == 0) {
					dup = true;
					break;
				}
			}
			if (dup) {
				continue;
			}
		}
		fputs(line, dst);
	}
	fclose(f);
	for (size_t i = 0; i < nseen; ++i) free(seen[i]);
	free(seen);
	return true;
}

static struct ast_decls *
parse_define(const char *argv0, const char *in, struct intern_table *itbl)
{
	if (!in || in[0] == '\0') {
		fprintf(stderr, "hare-pir: empty -D define\n");
		usage(argv0);
		exit(EXIT_USER);
	}
	struct ast_decls *decls = xcalloc(1, sizeof(struct ast_decls));
	decls->decl.decl_type = ADECL_CONST;
	struct ast_global_decl *def = &decls->decl.constant;

	struct token tok;
	struct lexer lexer;
	FILE *f = fmemopen((char *)in, strlen(in), "r");
	if (!f) {
		perror("fmemopen");
		exit(EXIT_ABNORMAL);
	}
	const char *d = "-D";
	sources = &d;
	lex_init(&lexer, f, 0, itbl);

	decls->decl.loc = lexer.loc;
	def->ident = parse_identifier(&lexer, NULL, NULL);
	def->type = NULL;
	if (lex(&lexer, &tok) == T_COLON) {
		def->type = parse_binding_type(&lexer);
		lex(&lexer, &tok);
	}
	if (tok.token != T_EQUAL) {
		lex_finish(&lexer);
		usage(argv0);
		exit(EXIT_USER);
	}
	def->init = parse_expression(&lexer);
	lex_finish(&lexer);
	return decls;
}

int
main(int argc, char *argv[])
{
	enum output_mode mode = OM_EXECUTABLE;
	const char *output = NULL;
	const char *typedefs = NULL;
	const char *modpath = NULL;
	const char *target_triple = NULL;
	const char *explicit_arch = NULL;
	const char *explicit_pirc = NULL;
	const char *opt_level = "-O0";
	bool is_test = false;
	bool emit_debug = false;
	bool no_rt = false;
	bool wrap_main = true;
	bool explicit_mainsym = false;

	struct unit unit = {0};
	struct lexer lexer;
	struct ast_decls *defines = NULL, **next_def = &defines;
	struct intern_table itbl;
	intern_init(&itbl);

	const char *mainsym = intern_copy(&itbl, "main");
	struct ident *mainident = intern_name(&itbl, mainsym);

	const char **ha_inputs = xcalloc((size_t)argc + 1, sizeof(char *));
	size_t nha_inputs = 0;
	const char **link_objs = xcalloc((size_t)argc + 1, sizeof(char *));
	size_t nlink_objs = 0;
	const char **link_libs = xcalloc((size_t)argc + 1, sizeof(char *));
	size_t nlink_libs = 0;

	for (int i = 1; i < argc; ++i) {
		const char *arg = argv[i];
		if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
			usage(argv[0]);
			return EXIT_SUCCESS;
		} else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--version") == 0) {
			printf("hare-pir (harec %s frontend -> PIR v1.0.0)\n", VERSION);
			return EXIT_SUCCESS;
		} else if (strcmp(arg, "--emit-pir") == 0) {
			mode = OM_EMIT_PIR;
		} else if (strcmp(arg, "--verify-hir") == 0) {
			mode = OM_VERIFY_HIR;
		} else if (strcmp(arg, "--interp") == 0) {
			mode = OM_INTERP;
		} else if (strcmp(arg, "-S") == 0 || strcmp(arg, "--emit-asm") == 0) {
			mode = OM_EMIT_ASM;
		} else if (strcmp(arg, "-c") == 0) {
			mode = OM_EMIT_OBJ;
		} else if (strcmp(arg, "-O0") == 0 || strcmp(arg, "-O1") == 0 ||
			   strcmp(arg, "-O2") == 0 || strcmp(arg, "-O3") == 0) {
			opt_level = arg;
		} else if (strncmp(arg, "--target=", 9) == 0) {
			target_triple = arg + 9;
		} else if (strcmp(arg, "--target") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			target_triple = argv[i];
		} else if (strncmp(arg, "--pirc=", 7) == 0) {
			explicit_pirc = arg + 7;
		} else if (strcmp(arg, "-g") == 0 || strcmp(arg, "--debug") == 0) {
			emit_debug = true;
		} else if (strcmp(arg, "--no-rt") == 0) {
			no_rt = true;
		} else if (strcmp(arg, "--no-main-wrapper") == 0) {
			wrap_main = false;
		} else if (strcmp(arg, "-o") == 0 || strcmp(arg, "--output") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			output = argv[i];
		} else if (strncmp(arg, "-o", 2) == 0 && arg[2] != '\0') {
			output = arg + 2;
		} else if (strncmp(arg, "-l", 2) == 0) {
			link_libs[nlink_libs++] = arg;
		} else if (strcmp(arg, "-a") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			explicit_arch = argv[i];
		} else if (strcmp(arg, "-D") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			*next_def = parse_define(argv[0], argv[i], &itbl);
			next_def = &(*next_def)->next;
		} else if (strcmp(arg, "-M") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			modpath = argv[i];
		} else if (strcmp(arg, "-m") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			mainsym = argv[i];
			explicit_mainsym = true;
			wrap_main = false;
		} else if (strcmp(arg, "-N") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			const char *ns_arg = argv[i];
			if (ns_arg[0] != '\0') {
				FILE *in = fmemopen((char *)ns_arg, strlen(ns_arg), "r");
				if (!in) { perror("fmemopen"); return EXIT_ABNORMAL; }
				const char *ns = "-N";
				sources = &ns;
				lex_init(&lexer, in, 0, &itbl);
				unit.ns = parse_identifier(&lexer, NULL, NULL);
				lex_finish(&lexer);
			} else {
				const char *s = intern_copy(&itbl, "");
				unit.ns = intern_name(&itbl, s);
			}
		} else if (strcmp(arg, "-T") == 0) {
			is_test = true;
		} else if (strcmp(arg, "-t") == 0) {
			if (++i >= argc) { usage(argv[0]); return EXIT_USER; }
			typedefs = argv[i];
		} else if (arg[0] == '-' && arg[1] != '\0') {
			fprintf(stderr, "hare-pir: unknown option '%s'\n", arg);
			usage(argv[0]);
			return EXIT_USER;
		} else if (has_suffix(arg, ".o") || has_suffix(arg, ".a")) {
			link_objs[nlink_objs++] = arg;
		} else {
			ha_inputs[nha_inputs++] = arg;
		}
	}

	if (nha_inputs == 0) {
		usage(argv[0]);
		return EXIT_USER;
	}

	/* Resolve paths for pirc and query canonical target info */
	char frontend_dir[PATH_MAX], repo_root[PATH_MAX], pirc_path[PATH_MAX];
	resolve_self_dir(argv[0], frontend_dir, sizeof(frontend_dir), repo_root, sizeof(repo_root));
	pir_common_resolve_pirc(explicit_pirc, repo_root, pirc_path, sizeof(pirc_path));

	PirCommonTargetInfo tinfo;
	if (!pir_common_query_target_info(pirc_path, target_triple, &tinfo)) {
		fprintf(stderr, "hare-pir: unsupported or invalid target '%s'\n",
		        target_triple ? target_triple : "<host>");
		return EXIT_USER;
	}
	target_triple = tinfo.triple;

	if (tinfo.ptr_bytes != 8 || tinfo.is_big_endian) {
		fprintf(stderr, "hare-pir: Hare language requires a 64-bit little-endian target "
		        "(got '%s': %d-byte pointers, %s-endian)\n",
		        tinfo.triple, tinfo.ptr_bytes,
		        tinfo.is_big_endian ? "big" : "little");
		return EXIT_USER;
	}

	enum arch target_arch = arch_from_pirc_arch(tinfo.arch);
	if (explicit_arch && !parse_arch_name(explicit_arch, &target_arch)) {
		fprintf(stderr, "hare-pir: unsupported Hare architecture '%s'\n", explicit_arch);
		return EXIT_USER;
	}

	if (explicit_mainsym) {
		mainsym = intern_copy(&itbl, mainsym);
	}
	builtin_types_init(target_arch);

	/* Parse all Hare source files in the module */
	struct ast_unit aunit = {0};
	struct ast_subunit *subunit = &aunit.subunits;

	nsources = nha_inputs;
	sources = xcalloc(nsources + 2, sizeof(char *));
	sources[0] = "<unknown>";
	for (size_t i = 0; i < nsources; ++i) {
		sources[i + 1] = ha_inputs[i];
	}
	full_sources = xcalloc(nsources + 2, sizeof(char *));
	memcpy((void *)full_sources, sources, sizeof(char *) * (nsources + 1));

	if (modpath) {
		size_t modlen = strlen(modpath);
		for (size_t i = 1; i <= nsources; ++i) {
			if (strncmp(sources[i], modpath, modlen) == 0) {
				sources[i] += modlen;
			}
		}
	}

	for (size_t i = 0; i < nsources; ++i) {
		FILE *in;
		const char *path = ha_inputs[i];
		if (strcmp(path, "-") == 0) {
			in = stdin;
			sources[i + 1] = "<stdin>";
		} else {
			in = fopen(path, "r");
			struct stat st;
			if (in && fstat(fileno(in), &st) == 0 && S_ISDIR(st.st_mode)) {
				fprintf(stderr, "hare-pir: unable to open %s: is a directory\n", path);
				fclose(in);
				return EXIT_USER;
			}
		}
		if (!in) {
			fprintf(stderr, "hare-pir: unable to open %s: %s\n", path, strerror(errno));
			return EXIT_ABNORMAL;
		}
		lex_init(&lexer, in, (int)(i + 1), &itbl);
		parse(&lexer, subunit);
		if (i + 1 < nsources) {
			subunit->next = xcalloc(1, sizeof(struct ast_subunit));
			subunit = subunit->next;
		}
		lex_finish(&lexer);
	}

	/* Run unmodified upstream harec semantic analyzer / typechecker */
	static type_store ts = {0};
	check(&ts, is_test, mainsym, mainident, defines, &aunit, &unit, &itbl);

	/* Emit .td typedefs file if requested (-t) */
	if (typedefs) {
		FILE *tout = fopen(typedefs, "w");
		if (!tout) {
			fprintf(stderr, "hare-pir: unable to open %s for writing: %s\n",
				typedefs, strerror(errno));
			return EXIT_ABNORMAL;
		}
		emit_typedefs(&unit, tout);
		fclose(tout);
	}

	struct gen_pir_options gopts = {
		.target_triple = target_triple,
		.emit_debug_locs = emit_debug,
		.wrap_main = (mode == OM_EMIT_OBJ) ? false : wrap_main,
		.interp_mode = (mode == OM_INTERP),
	};

	if (mode == OM_EMIT_PIR) {
		FILE *out = stdout;
		if (output) {
			out = fopen(output, "w");
			if (!out) {
				fprintf(stderr, "hare-pir: unable to open %s: %s\n",
					output, strerror(errno));
				return EXIT_ABNORMAL;
			}
		}
		gen_pir(&unit, &itbl, &gopts, out);
		if (output) fclose(out);
		return EXIT_SUCCESS;
	}

	/* Write emitted PIR to a unique temporary directory under TMPDIR */
	int rc = EXIT_ABNORMAL;
	char tmp_dir[PATH_MAX] = {0};
	char tmp_pir[PATH_MAX] = {0};
	char tmp_obj[PATH_MAX] = {0};
	bool has_tmp_dir = false;
	bool has_tmp_pir = false;
	bool has_tmp_obj = false;
	FILE *pf = NULL;
	char **largv = NULL;

	if (!pir_common_make_temp_dir("hare_pir", tmp_dir, sizeof(tmp_dir))) {
		fprintf(stderr, "hare-pir: unable to create temp dir: %s\n", strerror(errno));
		goto cleanup;
	}
	has_tmp_dir = true;

	snprintf(tmp_pir, sizeof(tmp_pir), "%s/mod.pir", tmp_dir);
	pf = fopen(tmp_pir, "w+");
	if (!pf) {
		fprintf(stderr, "hare-pir: unable to create temp file '%s': %s\n",
			tmp_pir, strerror(errno));
		goto cleanup;
	}
	has_tmp_pir = true;
	gen_pir(&unit, &itbl, &gopts, pf);

	if (mode == OM_INTERP && !no_rt) {
		char interp_rt[PATH_MAX];
		snprintf(interp_rt, sizeof(interp_rt), "%s/runtime/hare_pir_rt_interp.pir", frontend_dir);
		if (!append_interp_rt(pf, interp_rt)) {
			goto cleanup;
		}
	}
	fclose(pf);
	pf = NULL;

	if (mode == OM_VERIFY_HIR) {
		char *cmd[] = { pirc_path, "--verify-hir", tmp_pir, NULL };
		rc = pir_common_run_cmd("hare-pir", cmd);
		goto cleanup;
	}

	if (mode == OM_INTERP) {
		char *cmd[] = { pirc_path, "--interp", (char *)opt_level, tmp_pir, NULL };
		rc = pir_common_run_cmd("hare-pir", cmd);
		goto cleanup;
	}

	char tgt_flag[256];
	snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", target_triple);

	if (mode == OM_EMIT_ASM) {
		const char *out_path = output ? output : "a.s";
		char *cmd[] = { pirc_path, tgt_flag, (char *)opt_level, "-S",
		                tmp_pir, "-o", (char *)out_path, NULL };
		rc = pir_common_run_cmd("hare-pir", cmd);
		goto cleanup;
	}

	if (mode == OM_EMIT_OBJ) {
		const char *out_path = output ? output : "a.o";
		char *cmd[] = { pirc_path, tgt_flag, (char *)opt_level, "-c",
		                tmp_pir, "-o", (char *)out_path, NULL };
		rc = pir_common_run_cmd("hare-pir", cmd);
		goto cleanup;
	}

	/* OM_EXECUTABLE: compile PIR -> .o via pirc, then link with hare_pir_rt.o + pir_os.o + pir_rt.o */
	snprintf(tmp_obj, sizeof(tmp_obj), "%s/mod.o", tmp_dir);
	{
		char *cmd[] = { pirc_path, tgt_flag, (char *)opt_level, "-c",
		                tmp_pir, "-o", tmp_obj, NULL };
		rc = pir_common_run_cmd("hare-pir", cmd);
		has_tmp_obj = true;
		if (rc != 0) {
			goto cleanup;
		}
	}

	char rt_obj[PATH_MAX] = {0};
	char pal_obj[PATH_MAX] = {0};
	char pir_rt_obj[PATH_MAX] = {0};
	if (!no_rt) {
		char cache_dir[PATH_MAX], rt_src[PATH_MAX], pir_rt_src[PATH_MAX];
		snprintf(cache_dir, sizeof(cache_dir), "%s/build/rt_cache", frontend_dir);
		snprintf(rt_src, sizeof(rt_src), "%s/runtime/hare_pir_rt.c", frontend_dir);
		if (!pir_common_compile_rt_obj_atomic("hare-pir", cache_dir, rt_src, "hare_pir_rt",
		                                      tinfo.triple, tinfo.os, tinfo.arch,
		                                      rt_obj, sizeof(rt_obj))) {
			rc = 1;
			goto cleanup;
		}
		if (!pir_common_compile_pal_obj_atomic("hare-pir", repo_root, cache_dir,
		                                       &tinfo, pal_obj, sizeof(pal_obj))) {
			rc = 1;
			goto cleanup;
		}
		snprintf(pir_rt_src, sizeof(pir_rt_src), "%s/runtime/pir_rt.c", repo_root);
		if (!pir_common_compile_rt_obj_atomic("hare-pir", cache_dir, pir_rt_src, "pir_rt",
		                                      tinfo.triple, tinfo.os, tinfo.arch,
		                                      pir_rt_obj, sizeof(pir_rt_obj))) {
			rc = 1;
			goto cleanup;
		}
	}

	const char *cc = pir_common_resolve_cc();
	const char *exe_out = output ? output : "a.out";

	largv = xcalloc(nlink_objs + nlink_libs + 20, sizeof(char *));
	int lac = 0;
	largv[lac++] = (char *)cc;
	pir_common_append_macos_arch_flags(tinfo.os, tinfo.arch, largv, &lac);
	largv[lac++] = tmp_obj;
	if (!no_rt) {
		if (rt_obj[0]) largv[lac++] = rt_obj;
		if (pal_obj[0]) largv[lac++] = pal_obj;
		if (pir_rt_obj[0]) largv[lac++] = pir_rt_obj;
	}
	for (size_t i = 0; i < nlink_objs; ++i) {
		largv[lac++] = (char *)link_objs[i];
	}
	for (size_t i = 0; i < nlink_libs; ++i) {
		largv[lac++] = (char *)link_libs[i];
	}
	pir_common_append_pal_link_flags(tinfo.pal, true, !no_rt, largv, &lac);
	largv[lac++] = "-o";
	largv[lac++] = (char *)exe_out;
	largv[lac] = NULL;

	rc = pir_common_run_cmd("hare-pir", largv);

cleanup:
	if (pf) fclose(pf);
	free(largv);
	if (has_tmp_pir) unlink(tmp_pir);
	if (has_tmp_obj) unlink(tmp_obj);
	if (has_tmp_dir) rmdir(tmp_dir);
	return rc;
}
