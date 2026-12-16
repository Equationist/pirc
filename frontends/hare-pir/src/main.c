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

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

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

#undef malloc
#undef calloc
#undef realloc
#undef strdup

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

struct pir_target_info {
	char triple[128];
	char arch[32];
	char os[32];
	int ptr_bytes;
	bool is_big_endian;
};

static bool
query_pirc_target_info(const char *pirc_path, const char *req_triple,
                       struct pir_target_info *out)
{
	memset(out, 0, sizeof(*out));
	out->ptr_bytes = 8;

	int pipefd[2];
	if (pipe(pipefd) != 0) return false;

	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		char tgt_flag[256];
		char *argv[4];
		int ac = 0;
		argv[ac++] = (char *)pirc_path;
		if (req_triple && req_triple[0]) {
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
	for (;;) {
		if (total + 1 >= sizeof(buf)) break;
		ssize_t n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0) break;
		total += (size_t)n;
	}
	close(pipefd[0]);
	buf[total] = '\0';

	int status = 0;
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		return false;
	}

	char *p = buf;
	while (*p) {
		char *nl = strchr(p, '\n');
		if (nl) *nl = '\0';
		char *eq = strchr(p, '=');
		if (eq) {
			*eq = '\0';
			const char *k = p;
			const char *v = eq + 1;
			if (strcmp(k, "triple") == 0) snprintf(out->triple, sizeof(out->triple), "%s", v);
			else if (strcmp(k, "arch") == 0) snprintf(out->arch, sizeof(out->arch), "%s", v);
			else if (strcmp(k, "os") == 0) snprintf(out->os, sizeof(out->os), "%s", v);
			else if (strcmp(k, "ptr_bytes") == 0) out->ptr_bytes = atoi(v);
			else if (strcmp(k, "endian") == 0) out->is_big_endian = (strcmp(v, "big") == 0);
		}
		if (!nl) break;
		p = nl + 1;
	}
	return out->triple[0] != '\0' && out->arch[0] != '\0' && out->os[0] != '\0';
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

static bool
file_exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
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

static void
resolve_pirc_path(const char *explicit_pirc, const char *repo_root,
                  char *out, size_t out_sz)
{
	if (explicit_pirc && explicit_pirc[0]) {
		snprintf(out, out_sz, "%s", explicit_pirc);
		return;
	}
	const char *env = getenv("PIRC");
	if (env && env[0]) {
		snprintf(out, out_sz, "%s", env);
		return;
	}
	snprintf(out, out_sz, "%s/build/pirc", repo_root);
	if (file_exists(out)) return;
	snprintf(out, out_sz, "%s/build/pirc-san", repo_root);
	if (file_exists(out)) return;
	snprintf(out, out_sz, "pirc");
}

static int
run_cmd(char *const argv[])
{
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		execvp(argv[0], argv);
		fprintf(stderr, "hare-pir: failed to exec '%s': %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	int status = 0;
	if (waitpid(pid, &status, 0) < 0) {
		perror("waitpid");
		return 1;
	}
	if (WIFEXITED(status)) {
		return WEXITSTATUS(status);
	}
	if (WIFSIGNALED(status)) {
		return 128 + WTERMSIG(status);
	}
	return 1;
}

static bool
append_file_skip_target(FILE *dst, const char *src_path)
{
	FILE *f = fopen(src_path, "r");
	if (!f) {
		fprintf(stderr, "hare-pir: unable to open '%s': %s\n", src_path, strerror(errno));
		return false;
	}
	char line[4096];
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, ".target ", 8) == 0 || strncmp(line, "target ", 7) == 0) {
			continue;
		}
		fputs(line, dst);
	}
	fclose(f);
	return true;
}

static void
append_macos_arch_flags(const struct pir_target_info *tinfo, char **argv, int *ac)
{
	if (strcmp(tinfo->os, "macos") != 0) {
		return;
	}
	if (strcmp(tinfo->arch, "x86_64") == 0) {
		argv[(*ac)++] = "-arch";
		argv[(*ac)++] = "x86_64";
	} else if (strcmp(tinfo->arch, "aarch64") == 0) {
		argv[(*ac)++] = "-arch";
		argv[(*ac)++] = "arm64";
	}
}

static void
mkdir_p(const char *path)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s", path);
	size_t len = strlen(tmp);
	if (len == 0) return;
	if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
	for (char *p = tmp + 1; *p; ++p) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	mkdir(tmp, 0755);
}

static bool
ensure_rt_object(const char *frontend_dir, const struct pir_target_info *tinfo,
                 char *out_obj, size_t out_sz)
{
	const char *target_triple = tinfo->triple;
	char cache_dir[PATH_MAX];
	snprintf(cache_dir, sizeof(cache_dir), "%s/build/rt_cache", frontend_dir);
	mkdir_p(cache_dir);

	char rt_src[PATH_MAX];
	snprintf(rt_src, sizeof(rt_src), "%s/runtime/hare_pir_rt.c", frontend_dir);

	char safe_triple[128];
	size_t ti = 0;
	for (const char *p = target_triple; *p && ti + 1 < sizeof(safe_triple); ++p) {
		char c = *p;
		safe_triple[ti++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		                     (c >= '0' && c <= '9') || c == '_') ? c : '_';
	}
	safe_triple[ti] = '\0';
	snprintf(out_obj, out_sz, "%s/hare_pir_rt_%s.o", cache_dir, safe_triple);

	struct stat src_st, obj_st;
	if (stat(rt_src, &src_st) != 0) {
		fprintf(stderr, "hare-pir: runtime source not found at '%s'\n", rt_src);
		return false;
	}
	if (stat(out_obj, &obj_st) == 0 && obj_st.st_mtime >= src_st.st_mtime) {
		return true;
	}

	const char *cc = getenv("CC");
	if (!cc || !cc[0]) cc = "cc";

	char *argv[16];
	int ac = 0;
	argv[ac++] = (char *)cc;
	argv[ac++] = "-std=c99";
	argv[ac++] = "-O2";
	argv[ac++] = "-c";
	append_macos_arch_flags(tinfo, argv, &ac);
	argv[ac++] = rt_src;
	argv[ac++] = "-o";
	argv[ac++] = out_obj;
	argv[ac] = NULL;

	return run_cmd(argv) == 0;
}

static struct ast_decls *
parse_define(const char *argv0, const char *in, struct intern_table *itbl)
{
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

	const char **ha_inputs = calloc((size_t)argc + 1, sizeof(char *));
	size_t nha_inputs = 0;
	const char **link_objs = calloc((size_t)argc + 1, sizeof(char *));
	size_t nlink_objs = 0;
	const char **link_libs = calloc((size_t)argc + 1, sizeof(char *));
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
	resolve_pirc_path(explicit_pirc, repo_root, pirc_path, sizeof(pirc_path));

	struct pir_target_info tinfo;
	if (!query_pirc_target_info(pirc_path, target_triple, &tinfo)) {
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
	const char *td = getenv("TMPDIR");
	if (!td || td[0] == '\0') td = "/tmp";
	size_t dlen = strlen(td);
	while (dlen > 1 && td[dlen - 1] == '/') dlen--;
	char tmp_dir[PATH_MAX];
	int tn = (dlen == 1 && td[0] == '/')
	             ? snprintf(tmp_dir, sizeof(tmp_dir), "/hare_pir_XXXXXX")
	             : snprintf(tmp_dir, sizeof(tmp_dir), "%.*s/hare_pir_XXXXXX", (int)dlen, td);
	if (tn < 0 || (size_t)tn >= sizeof(tmp_dir) || !mkdtemp(tmp_dir)) {
		fprintf(stderr, "hare-pir: unable to create temp dir: %s\n", strerror(errno));
		return EXIT_ABNORMAL;
	}
	char tmp_pir[PATH_MAX];
	snprintf(tmp_pir, sizeof(tmp_pir), "%s/mod.pir", tmp_dir);
	FILE *pf = fopen(tmp_pir, "w");
	if (!pf) {
		fprintf(stderr, "hare-pir: unable to create temp file '%s': %s\n",
			tmp_pir, strerror(errno));
		rmdir(tmp_dir);
		return EXIT_ABNORMAL;
	}
	gen_pir(&unit, &itbl, &gopts, pf);

	if (mode == OM_INTERP && !no_rt) {
		char interp_rt[PATH_MAX];
		snprintf(interp_rt, sizeof(interp_rt), "%s/runtime/hare_pir_rt_interp.pir", frontend_dir);
		if (!append_file_skip_target(pf, interp_rt)) {
			fclose(pf);
			unlink(tmp_pir);
			rmdir(tmp_dir);
			return EXIT_ABNORMAL;
		}
	}
	fclose(pf);

	int rc = 0;
	if (mode == OM_VERIFY_HIR) {
		char *cmd[] = { pirc_path, "--verify-hir", tmp_pir, NULL };
		rc = run_cmd(cmd);
		unlink(tmp_pir);
		rmdir(tmp_dir);
		return rc;
	}

	if (mode == OM_INTERP) {
		char *cmd[] = { pirc_path, "--interp", (char *)opt_level, tmp_pir, NULL };
		rc = run_cmd(cmd);
		unlink(tmp_pir);
		rmdir(tmp_dir);
		return rc;
	}

	char tgt_flag[256];
	snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", target_triple);

	if (mode == OM_EMIT_ASM) {
		const char *out_path = output ? output : "a.s";
		char *cmd[] = { pirc_path, tgt_flag, (char *)opt_level, "-S",
		                tmp_pir, "-o", (char *)out_path, NULL };
		rc = run_cmd(cmd);
		unlink(tmp_pir);
		rmdir(tmp_dir);
		return rc;
	}

	if (mode == OM_EMIT_OBJ) {
		const char *out_path = output ? output : "a.o";
		char *cmd[] = { pirc_path, tgt_flag, (char *)opt_level, "-c",
		                tmp_pir, "-o", (char *)out_path, NULL };
		rc = run_cmd(cmd);
		unlink(tmp_pir);
		rmdir(tmp_dir);
		return rc;
	}

	/* OM_EXECUTABLE: compile PIR -> .o via pirc, then link with hare_pir_rt.o */
	char tmp_obj[PATH_MAX];
	snprintf(tmp_obj, sizeof(tmp_obj), "%s/mod.o", tmp_dir);
	{
		char *cmd[] = { pirc_path, tgt_flag, (char *)opt_level, "-c",
		                tmp_pir, "-o", tmp_obj, NULL };
		rc = run_cmd(cmd);
		unlink(tmp_pir);
		if (rc != 0) {
			unlink(tmp_obj);
			rmdir(tmp_dir);
			return rc;
		}
	}

	char rt_obj[PATH_MAX] = {0};
	if (!no_rt) {
		if (!ensure_rt_object(frontend_dir, &tinfo, rt_obj, sizeof(rt_obj))) {
			unlink(tmp_obj);
			rmdir(tmp_dir);
			return 1;
		}
	}

	const char *cc = getenv("CC");
	if (!cc || !cc[0]) cc = "cc";
	const char *exe_out = output ? output : "a.out";

	char **largv = calloc(nlink_objs + nlink_libs + 16, sizeof(char *));
	int lac = 0;
	largv[lac++] = (char *)cc;
	append_macos_arch_flags(&tinfo, largv, &lac);
	largv[lac++] = tmp_obj;
	if (!no_rt && rt_obj[0]) {
		largv[lac++] = rt_obj;
	}
	for (size_t i = 0; i < nlink_objs; ++i) {
		largv[lac++] = (char *)link_objs[i];
	}
	for (size_t i = 0; i < nlink_libs; ++i) {
		largv[lac++] = (char *)link_libs[i];
	}
	largv[lac++] = "-lm";
	largv[lac++] = "-o";
	largv[lac++] = (char *)exe_out;
	largv[lac] = NULL;

	rc = run_cmd(largv);
	free(largv);
	unlink(tmp_obj);
	rmdir(tmp_dir);
	return rc;
}
